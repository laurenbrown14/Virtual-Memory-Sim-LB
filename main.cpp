#include <iostream>
#include <iomanip>
#include <string>
#include <vector>
#include <queue>
#include <list>
#include <unordered_map>
#include <unordered_set>
#include <climits>
#include <getopt.h>
#include <unistd.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <sys/errno.h>
#include <sys/user.h>

#ifndef PAGE_SHIFT
#define PAGE_SHIFT 12
#endif

class Replacer {
protected:
    size_t max_pages;
    size_t refs = 0;
    size_t faults = 0;
    std::unordered_set<unsigned long long> resident;

public:
    explicit Replacer(size_t n) : max_pages(n) {}
    virtual ~Replacer() = default;

    virtual bool reference(unsigned long long page) = 0;

    size_t get_refs() const { return refs; }
    size_t get_faults() const { return faults; }
};

class FifoReplacer : public Replacer {
    std::queue<unsigned long long> order;

public:
    explicit FifoReplacer(size_t n) : Replacer(n) {}

    bool reference(unsigned long long page) override {
        refs++;
        if (resident.count(page)) return false;

        faults++;
        if (resident.size() >= max_pages && !order.empty()) {
            unsigned long long victim = order.front();
            order.pop();
            resident.erase(victim);
        }
        resident.insert(page);
        order.push(page);
        return true;
    }
};

class LruReplacer : public Replacer {
    std::list<unsigned long long> recent;  
    std::unordered_map<unsigned long long, std::list<unsigned long long>::iterator> pos;

public:
    explicit LruReplacer(size_t n) : Replacer(n) {}

    bool reference(unsigned long long page) override {
        refs++;
        auto it = pos.find(page);
        if (it != pos.end()) {
            recent.erase(it->second);
            recent.push_back(page);
            pos[page] = std::prev(recent.end());
            return false;
        }

        faults++;
        if (resident.size() >= max_pages && !recent.empty()) {
            unsigned long long victim = recent.front();
            recent.pop_front();
            pos.erase(victim);
            resident.erase(victim);
        }
        recent.push_back(page);
        pos[page] = std::prev(recent.end());
        resident.insert(page);
        return true;
    }
};

class ClockReplacer : public Replacer {
    struct Slot {
        unsigned long long page;
        bool ref_bit;
    };
    std::vector<Slot> hand_table;
    size_t hand = 0;

public:
    explicit ClockReplacer(size_t n) : Replacer(n) {}

    bool reference(unsigned long long page) override {
        refs++;
        for (auto &slot : hand_table) {
            if (slot.page == page) {
                slot.ref_bit = true;
                return false;
            }
        }

        faults++;
        if (hand_table.size() < max_pages) {
            hand_table.push_back({page, true});
            return true;
        }

        while (!hand_table.empty()) {
            if (!hand_table[hand].ref_bit) {
                hand_table[hand] = {page, true};
                hand = (hand + 1) % max_pages;
                return true;
            }
            hand_table[hand].ref_bit = false;
            hand = (hand + 1) % max_pages;
        }
        return true;
    }
};

class LfuReplacer : public Replacer {
    std::unordered_map<unsigned long long, size_t> freq;

public:
    explicit LfuReplacer(size_t n) : Replacer(n) {}

    bool reference(unsigned long long page) override {
        refs++;
        if (resident.count(page)) {
            freq[page]++;
            return false;
        }

        faults++;
        if (resident.size() >= max_pages && !resident.empty()) {
            unsigned long long victim = 0;
            size_t min_freq = ULLONG_MAX;
            for (auto p : resident) {
                size_t f = freq[p];
                if (f < min_freq) {
                    min_freq = f;
                    victim = p;
                }
            }
            resident.erase(victim);
            freq.erase(victim);
        }
        resident.insert(page);
        freq[page] = 1;
        return true;
    }
};

static Replacer *make_replacer(const std::string &policy, size_t n) {
    if (policy == "fifo")  return new FifoReplacer(n);
    if (policy == "lru")   return new LruReplacer(n);
    if (policy == "clock") return new ClockReplacer(n);
    if (policy == "lfu")   return new LfuReplacer(n);
    return nullptr;
}

int main(int argc, char *argv[]) {
    std::string policy = "fifo";
    size_t num_pages = 10;
    bool verbose = false;
    bool quiet = false;

    int opt;
    while ((opt = getopt(argc, argv, "+p:n:vq")) != -1) {
        switch (opt) {
            case 'p':
                policy = optarg;
                break;
            case 'n':
                num_pages = static_cast<size_t>(std::stoul(optarg));
                break;
            case 'v':
                verbose = true;
                break;
            case 'q':
                quiet = true;
                break;
            default:
                std::cerr << "Usage: " << argv[0] << " [-p fifo|lru|clock|lfu] [-n N] [-v] [-q] cmd [args...]\n";
                return 1;
        }
    }

    if (optind >= argc) {
        std::cerr << "Missing target command to trace.\n";
        return 1;
    }

    Replacer *sim = make_replacer(policy, num_pages);
    if (!sim) {
        std::cerr << "Unknown policy: " << policy << "\n";
        return 1;
    }

    pid_t ch_pid = fork();
    if (ch_pid == 0) {
        ptrace(static_cast<__ptrace_request>(PTRACE_TRACEME), getpid(), nullptr, nullptr);
        raise(SIGSTOP); 
        std::vector<char *> args;
        for (int i = optind; i < argc; ++i) {
            args.push_back(argv[i]);
        }
        args.push_back(nullptr);
        execvp(args[0], args.data());
        perror("execvp");
        _exit(1);
    } else {
        struct user_regs_struct regs;
        unsigned long long prev_page = ULLONG_MAX;
        bool has_prev_page = false;

        wait(nullptr);
        perror("After first wait in parent");

        ptrace(static_cast<__ptrace_request>(PTRACE_SINGLESTEP), ch_pid, nullptr, nullptr);
        perror("After PTRACE_SINGLESTEP");

        while (true) {
            errno = 0;
            pid_t who = wait(nullptr);
            if (who == -1 || errno) {
                if (errno && errno != ECHILD) {
                    perror("After parent wait in loop");
                }
                break;
            }

            if (ptrace(static_cast<__ptrace_request>(PTRACE_GETREGS), ch_pid, nullptr, &regs) == -1) {
                break;
            }

            unsigned long long mem_addr = regs.rip;
            unsigned long long pg_num = mem_addr >> PAGE_SHIFT;
            bool is_fault = sim->reference(pg_num);
            bool page_changed = !has_prev_page || (pg_num != prev_page);

            if (quiet) {
                if (is_fault) {
                    std::cout << "Page Fault #" << sim->get_faults()
                              << " at " << std::hex << mem_addr << std::dec << "\n";
                }
            } else if (verbose) {
                std::cout << "[" << sim->get_refs() << "/" << sim->get_faults()
                          << "] At: " << std::hex << mem_addr;
                if (page_changed) {
                    std::cout << "  Page: " << pg_num;
                }
                std::cout << std::dec << "\n";
            } else if (page_changed) {
                std::cout << "[" << sim->get_refs() << "/" << sim->get_faults()
                          << "] At: " << std::hex << mem_addr
                          << "  Page: " << pg_num << std::dec << "\n";
            }

            prev_page = pg_num;
            has_prev_page = true;

            ptrace(static_cast<__ptrace_request>(PTRACE_SINGLESTEP), ch_pid, nullptr, nullptr);
        }

        double pct = (sim->get_refs() > 0)
            ? (100.0 * static_cast<double>(sim->get_faults()) / static_cast<double>(sim->get_refs()))
            : 0.0;
        std::cout << "Page Allocation: " << num_pages
                  << ", RefCount: " << sim->get_refs()
                  << ", Page Faults: " << sim->get_faults()
                  << " (" << std::fixed << std::setprecision(4) << pct << "%)\n";
        std::cout << "From Parent" << std::endl;

        delete sim;
    }
    return 0;
}
