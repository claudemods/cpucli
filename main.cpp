#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <thread>
#include <chrono>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <ctime>
#include <iomanip>
#include <algorithm>

#include <unistd.h>
#include <termios.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <poll.h>

// libsensors (C library, but we'll wrap it)
#include <sensors/sensors.h>
#include <sensors/error.h>

class CoreUsage {
public:
    struct CpuStats {
        unsigned long long user = 0;
        unsigned long long nice = 0;
        unsigned long long system = 0;
        unsigned long long idle = 0;
        unsigned long long total = 0;
        int id = -1;
    };

    struct Config {
        int bar_width = 40;
        bool use_color = true;
        bool show_temp = true;
        std::chrono::microseconds interval{200000}; // 200ms
    };

    CoreUsage() = default;
    ~CoreUsage();
    
    bool initialize(int argc, char** argv);
    void run();

private:
    // Constants
    static constexpr int MAX_CPUS = 256;
    static constexpr int TERM_WIDTH_FALLBACK = 80;
    static constexpr const char* STAT_FILE = "/proc/stat";
    static constexpr const char* VERSION = "1.0.5";
    
    // ANSI color codes
    static constexpr const char* COLOR_RESET = "\033[0m";
    static constexpr const char* COLOR_GREEN = "\033[32m";
    static constexpr const char* COLOR_YELLOW = "\033[33m";
    static constexpr const char* COLOR_RED = "\033[31m";

    // Member variables
    Config config_;
    std::atomic<bool> should_terminate_{false};
    std::atomic<bool> window_changed_{false};
    bool terminal_modified_ = false;
    struct termios old_termios_{};
    
    std::vector<CpuStats> prev_stats_;
    std::vector<int> cpu_ids_;
    bool first_run_ = true;

    // Signal handlers
    static void signal_handler(int sig);
    static CoreUsage* instance_; // For signal handler access

    // Helper functions
    bool setup_signal_handlers();
    void set_nonblocking_terminal(bool enable);
    void restore_terminal();
    void cleanup();

    // Parsing functions
    bool parse_arguments(int argc, char** argv);
    std::vector<CpuStats> read_cpu_stats();
    float get_cpu_frequency(int cpu_id);
    float get_cpu_temperature();
    void get_memory_usage(unsigned long long& used_mem, unsigned long long& total_mem);

    // Display functions
    void clear_screen();
    void print_centered(const std::string& text);
    void print_bar(float percent);
    void print_core_usage_bars();
    void print_cpu_temperature();
    void print_memory_usage();
};

// Static member definition
CoreUsage* CoreUsage::instance_ = nullptr;

CoreUsage::~CoreUsage() {
    cleanup();
}

bool CoreUsage::initialize(int argc, char** argv) {
    instance_ = this;
    
    if (!parse_arguments(argc, argv)) {
        return false;
    }

    if (!setup_signal_handlers()) {
        std::cerr << "Error: Could not set signal handlers: " << strerror(errno) << std::endl;
        return false;
    }

    if (isatty(STDIN_FILENO)) {
        set_nonblocking_terminal(true);
        terminal_modified_ = true;
    }

    if (sensors_init(nullptr) != 0) {
        std::cerr << "Error: Could not initialize libsensors: " << sensors_strerror(errno) << std::endl;
        return false;
    }

    return true;
}

void CoreUsage::signal_handler(int sig) {
    if (instance_) {
        if (sig == SIGWINCH) {
            instance_->window_changed_ = true;
            return;
        }
        instance_->should_terminate_ = true;
    }
}

bool CoreUsage::setup_signal_handlers() {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    
    return (sigaction(SIGINT, &sa, nullptr) != -1) &&
           (sigaction(SIGTERM, &sa, nullptr) != -1) &&
           (sigaction(SIGHUP, &sa, nullptr) != -1) &&
           (sigaction(SIGWINCH, &sa, nullptr) != -1);
}

void CoreUsage::set_nonblocking_terminal(bool enable) {
    if (enable) {
        if (tcgetattr(STDIN_FILENO, &old_termios_) == -1) {
            perror("Error: tcgetattr failed");
            cleanup();
            std::exit(EXIT_FAILURE);
        }
        
        struct termios new_termios = old_termios_;
        new_termios.c_lflag &= ~(ICANON | ECHO);
        if (tcsetattr(STDIN_FILENO, TCSANOW, &new_termios) == -1) {
            perror("Error: tcsetattr failed");
            cleanup();
            std::exit(EXIT_FAILURE);
        }
        
        if (fcntl(STDIN_FILENO, F_SETFL, O_NONBLOCK) == -1) {
            perror("Error: fcntl (O_NONBLOCK) failed");
            cleanup();
            std::exit(EXIT_FAILURE);
        }
    } else {
        if (tcsetattr(STDIN_FILENO, TCSANOW, &old_termios_) == -1) {
            perror("Error: tcsetattr (restore) failed");
        }
        if (fcntl(STDIN_FILENO, F_SETFL, 0) == -1) {
            perror("Error: fcntl (restore) failed");
        }
    }
}

void CoreUsage::restore_terminal() {
    if (terminal_modified_ && isatty(STDIN_FILENO)) {
        set_nonblocking_terminal(false);
        terminal_modified_ = false;
    }
}

void CoreUsage::cleanup() {
    restore_terminal();
    sensors_cleanup();
}

bool CoreUsage::parse_arguments(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        
        if (arg == "--interval" && i + 1 < argc) {
            try {
                long ms = std::stol(argv[++i]);
                if (ms <= 0 || ms >= 60000) {
                    std::cerr << "Error: Invalid interval value '" << argv[i] 
                              << "'. Must be a positive integer < 60000." << std::endl;
                    return false;
                }
                config_.interval = std::chrono::milliseconds(ms);
            } catch (const std::exception& e) {
                std::cerr << "Error: Invalid interval value '" << argv[i] 
                          << "': " << e.what() << std::endl;
                return false;
            }
        }
        else if (arg == "--bar-width" && i + 1 < argc) {
            try {
                int width = std::stoi(argv[++i]);
                if (width < 5 || width > 200) {
                    std::cerr << "Error: Invalid bar width value '" << argv[i] 
                              << "'. Must be between 5 and 200." << std::endl;
                    return false;
                }
                config_.bar_width = width;
            } catch (const std::exception& e) {
                std::cerr << "Error: Invalid bar width value '" << argv[i] 
                          << "': " << e.what() << std::endl;
                return false;
            }
        }
        else if (arg == "--no-color") {
            config_.use_color = false;
        }
        else if (arg == "--no-temp") {
            config_.show_temp = false;
        }
        else if (arg == "--help") {
            std::cout << "coreusage v." << VERSION << "\n"
                      << "Options:\n"
                      << "  --interval <ms>   Sample interval (default 200 ms)\n"
                      << "  --bar-width <n>   Width of the bar (default 40)\n"
                      << "  --no-color        Disable ANSI colors\n"
                      << "  --no-temp         Hide temperature line\n";
            std::exit(EXIT_SUCCESS);
        }
        else {
            std::cerr << "Error: Unknown option '" << arg << "'\n"
                      << "Use --help for usage information." << std::endl;
            return false;
        }
    }
    return true;
}

std::vector<CoreUsage::CpuStats> CoreUsage::read_cpu_stats() {
    std::vector<CpuStats> stats;
    std::ifstream file(STAT_FILE);
    
    if (!file.is_open()) {
        std::cerr << "Error: Could not open " << STAT_FILE << ": " << strerror(errno) << std::endl;
        return stats;
    }

    std::string line;
    while (std::getline(file, line)) {
        if (line.compare(0, 3, "cpu") != 0 || !std::isdigit(line[3])) {
            continue;
        }

        std::istringstream iss(line);
        std::string cpu_label;
        iss >> cpu_label;
        
        // Extract CPU ID from "cpuX"
        int cpu_id;
        if (sscanf(cpu_label.c_str(), "cpu%d", &cpu_id) != 1) {
            continue;
        }

        CpuStats cpu_stat;
        cpu_stat.id = cpu_id;
        
        // Parse the CPU time fields
        unsigned long long fields[10] = {0};
        int field_count = 0;
        
        while (iss && field_count < 10) {
            iss >> fields[field_count++];
        }

        if (field_count >= 5) {
            cpu_stat.user = fields[0];
            cpu_stat.nice = fields[1];
            cpu_stat.system = fields[2];
            cpu_stat.idle = fields[3] + (field_count >= 6 ? fields[4] : 0); // idle + iowait
            
            // Calculate total
            cpu_stat.total = cpu_stat.user + cpu_stat.nice + cpu_stat.system + fields[3];
            for (int i = 4; i < field_count; ++i) {
                cpu_stat.total += fields[i];
            }
            
            stats.push_back(cpu_stat);
        }
    }

    return stats;
}

float CoreUsage::get_cpu_frequency(int cpu_id) {
    std::vector<std::string> paths = {
        "/sys/devices/system/cpu/cpu" + std::to_string(cpu_id) + "/cpufreq/scaling_cur_freq",
        "/sys/devices/system/cpu/cpu" + std::to_string(cpu_id) + "/cpufreq/cpuinfo_cur_freq"
    };

    for (const auto& path : paths) {
        std::ifstream file(path);
        if (file.is_open()) {
            long freq_khz;
            if (file >> freq_khz) {
                if (freq_khz >= 0 && freq_khz <= 10000000) {
                    return freq_khz / 1000.0f;
                }
            }
        }
    }
    
    return 0.0f;
}

float CoreUsage::get_cpu_temperature() {
    const sensors_chip_name* chip = nullptr;
    int chip_nr = 0;
    
    while ((chip = sensors_get_detected_chips(nullptr, &chip_nr)) != nullptr) {
        const sensors_feature* feature = nullptr;
        int feat_nr = 0;
        
        while ((feature = sensors_get_features(chip, &feat_nr)) != nullptr) {
            if (feature->type == SENSORS_FEATURE_TEMP) {
                const sensors_subfeature* subf = sensors_get_subfeature(chip, feature, SENSORS_SUBFEATURE_TEMP_INPUT);
                if (subf) {
                    double value = 0.0;
                    if (sensors_get_value(chip, subf->number, &value) == 0) {
                        return static_cast<float>(value);
                    }
                }
            }
        }
    }
    
    return -1.0f; // Indicate not found
}

void CoreUsage::get_memory_usage(unsigned long long& used_mem, unsigned long long& total_mem) {
    used_mem = 0;
    total_mem = 0;
    
    std::ifstream file("/proc/meminfo");
    if (!file.is_open()) {
        return;
    }

    std::string line;
    unsigned long long mem_total = 0, mem_free = 0, buffers = 0, cached = 0, s_reclaimable = 0;

    while (std::getline(file, line)) {
        std::istringstream iss(line);
        std::string key;
        unsigned long long value;
        std::string unit;
        
        iss >> key >> value >> unit;
        
        if (key == "MemTotal:") {
            mem_total = value;
        } else if (key == "MemFree:") {
            mem_free = value;
        } else if (key == "Buffers:") {
            buffers = value;
        } else if (key == "Cached:") {
            cached = value;
        } else if (key == "SReclaimable:") {
            s_reclaimable = value;
        }
    }

    if (mem_total > 0) {
        total_mem = mem_total;
        used_mem = mem_total - mem_free - buffers - cached - s_reclaimable;
    }
}

void CoreUsage::clear_screen() {
    std::cout << "\033[H\033[J";
}

void CoreUsage::print_centered(const std::string& text) {
    struct winsize w;
    int width = TERM_WIDTH_FALLBACK;
    
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) != -1 && w.ws_col > 0) {
        width = w.ws_col;
    }

    int len = text.length();
    int pad = (width - len) / 2;
    
    if (pad > 0) {
        std::cout << std::string(pad, ' ');
    }
    std::cout << text;
}

void CoreUsage::print_bar(float percent) {
    int filled = static_cast<int>(percent * config_.bar_width / 100.0f);
    bool is_tty = isatty(STDOUT_FILENO);
    
    const char* color = COLOR_GREEN;
    if (percent >= 80) {
        color = COLOR_RED;
    } else if (percent >= 50) {
        color = COLOR_YELLOW;
    }

    if (config_.use_color && is_tty) {
        std::cout << color << "[";
    } else {
        std::cout << "[";
    }

    for (int i = 0; i < config_.bar_width; ++i) {
        std::cout << (i < filled ? "█" : " ");
    }

    if (config_.use_color && is_tty) {
        std::cout << "]" << COLOR_RESET;
    } else {
        std::cout << "]";
    }
}

void CoreUsage::print_core_usage_bars() {
    auto current_stats = read_cpu_stats();
    if (current_stats.empty()) {
        std::cerr << "Error: Could not read CPU statistics." << std::endl;
        return;
    }

    if (first_run_) {
        prev_stats_ = current_stats;
        first_run_ = false;
        // Initialize CPU IDs
        for (const auto& stat : current_stats) {
            cpu_ids_.push_back(stat.id);
        }
        return; // Skip first frame for accurate delta calculation
    }

    std::cout << "\n";
    
    struct winsize w;
    int width = TERM_WIDTH_FALLBACK;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) != -1 && w.ws_col > 0) {
        width = w.ws_col;
    }

    print_centered("=== CPU Usage & Frequency per Core ===\n\n");
    
    // Print table header
    std::string header = "Core    Usage    Frequency              Load";
    int header_pad = std::max(0, (width - static_cast<int>(header.length())) / 2);
    std::cout << std::string(header_pad, ' ') << header << "\n";

    for (size_t i = 0; i < current_stats.size() && i < prev_stats_.size(); ++i) {
        const auto& curr = current_stats[i];
        const auto& prev = prev_stats_[i];

        unsigned long long idle_diff = curr.idle - prev.idle;
        unsigned long long total_diff = curr.total - prev.total;
        float usage = total_diff ? 100.0f * (total_diff - idle_diff) / total_diff : 0.0f;

        float freq_mhz = get_cpu_frequency(curr.id);

        // Format the line
        std::ostringstream line;
        line << "CPU " << std::setw(3) << curr.id << " "
             << std::fixed << std::setprecision(1) << std::setw(6) << usage << "%  "
             << std::setw(8) << std::setprecision(2) << freq_mhz << " MHz  ";

        std::string line_str = line.str();
        int line_len = line_str.length() + config_.bar_width + (config_.use_color ? strlen(COLOR_RESET) : 0) + 2;
        int pad = std::max(0, (width - line_len) / 2);

        if (pad > 0) {
            std::cout << std::string(pad, ' ');
        }
        std::cout << line_str;
        print_bar(usage);
        std::cout << "\n";
    }

    prev_stats_ = current_stats;
}

void CoreUsage::print_cpu_temperature() {
    float temp = get_cpu_temperature();
    
    if (temp < 0) {
        print_centered("CPU temperature: not available\n");
        return;
    }

    struct winsize w;
    int width = TERM_WIDTH_FALLBACK;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) != -1 && w.ws_col > 0) {
        width = w.ws_col;
    }

    std::ostringstream line;
    line << "CPU Temp: " << std::fixed << std::setprecision(1) << temp << "°C ";
    std::string line_str = line.str();
    
    int line_len = line_str.length() + config_.bar_width + (config_.use_color ? strlen(COLOR_RESET) : 0) + 2;
    int pad = std::max(0, (width - line_len) / 2);

    std::cout << "\n";
    if (pad > 0) {
        std::cout << std::string(pad, ' ');
    }
    std::cout << line_str;
    
    float percent = std::clamp(temp, 0.0f, 100.0f);
    print_bar(percent);
    std::cout << "\n";
}

void CoreUsage::print_memory_usage() {
    unsigned long long used_mem, total_mem;
    get_memory_usage(used_mem, total_mem);
    
    if (total_mem == 0) {
        return;
    }

    struct winsize w;
    int width = TERM_WIDTH_FALLBACK;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) != -1 && w.ws_col > 0) {
        width = w.ws_col;
    }

    double used_mb = used_mem / 1024.0;
    double total_mb = total_mem / 1024.0;
    float percent = static_cast<float>(used_mem) / total_mem * 100.0f;

    std::ostringstream line;
    line << "Mem: " << std::fixed << std::setprecision(0) << std::setw(6) << used_mb 
         << "/" << std::setw(6) << total_mb << " MB ";
    std::string line_str = line.str();
    
    int line_len = line_str.length() + config_.bar_width + (config_.use_color ? strlen(COLOR_RESET) : 0) + 2;
    int pad = std::max(0, (width - line_len) / 2);

    std::cout << "\n";
    if (pad > 0) {
        std::cout << std::string(pad, ' ');
    }
    std::cout << line_str;
    print_bar(percent);
    std::cout << "\n";
}

void CoreUsage::run() {
    clear_screen();

    struct pollfd fds[1];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;

    while (!should_terminate_) {
        if (window_changed_) {
            window_changed_ = false;
            clear_screen();
        } else {
            std::cout << "\033[H"; // Move cursor to home
        }

        print_core_usage_bars();
        
        if (config_.show_temp) {
            print_cpu_temperature();
        }
        
        print_memory_usage();
        
        std::cout << "\033[J"; // Clear to end of screen
        
        print_centered("\nPress 'q' or ESC to quit.\n");
        
        std::cout.flush();

        // Wait for input or timeout
        int timeout_ms = config_.interval.count() / 1000;
        int ret = poll(fds, 1, timeout_ms);

        if (ret > 0) {
            if (fds[0].revents & POLLIN) {
                int c = getchar();
                if (c == 'q' || c == 27) { // 27 = ESC
                    break;
                }
            }
        } else if (ret == -1 && errno != EINTR) {
            perror("Error: poll failed");
            break;
        }
    }

    // Print exit message
    const char* libsensors_ver = libsensors_version ? libsensors_version : "unknown";
    std::ostringstream exit_msg;
    exit_msg << "coreusage v." << VERSION << " - libsensors v." << libsensors_ver << " - Exiting...\n";
    print_centered(exit_msg.str());
}

int main(int argc, char** argv) {
    CoreUsage app;
    
    if (!app.initialize(argc, argv)) {
        return EXIT_FAILURE;
    }
    
    app.run();
    return EXIT_SUCCESS;
}
