#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <linux/hdreg.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace {

std::atomic<bool> g_running{true};

void handle_signal(int) {
    g_running.store(false);
}

std::string trim(const std::string &s) {
    const size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    const size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

std::vector<std::string> split(const std::string &s, char delim) {
    std::vector<std::string> tokens;
    size_t start = 0;
    while (true) {
        const size_t pos = s.find(delim, start);
        if (pos == std::string::npos) {
            tokens.push_back(s.substr(start));
            break;
        }
        tokens.push_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return tokens;
}

struct BlockStat {
    uint64_t read_ios = 0;
    uint64_t read_sectors = 0;
    uint64_t write_ios = 0;
    uint64_t write_sectors = 0;
};

struct BlockWatcher {
    std::string dev_name;
    std::string stat_path;
    bool initialized = false;
    bool warned = false;
    BlockStat prev{};

    bool poll_active(uint64_t min_sectors) {
        std::ifstream f(stat_path);
        if (!f.is_open()) {
            if (!warned) {
                std::cerr << "Failed to open " << stat_path << "\n";
                warned = true;
            }
            return false;
        }
        warned = false;

        uint64_t r_io = 0, r_mrg = 0, r_sec = 0, r_ticks = 0;
        uint64_t w_io = 0, w_mrg = 0, w_sec = 0;
        if (!(f >> r_io >> r_mrg >> r_sec >> r_ticks >> w_io >> w_mrg >> w_sec)) {
            return false;
        }

        BlockStat cur{r_io, r_sec, w_io, w_sec};
        if (!initialized) {
            prev = cur;
            initialized = true;
            return false;
        }

        const uint64_t d_ios = (cur.read_ios - prev.read_ios) + (cur.write_ios - prev.write_ios);
        const uint64_t d_sec = (cur.read_sectors - prev.read_sectors) + (cur.write_sectors - prev.write_sectors);
        prev = cur;

        if (min_sectors == 0) {
            return d_ios > 0 || d_sec > 0;
        }
        return d_sec >= min_sectors;
    }
};

enum class LedMode {
    None,
    Fault,
    Idle,
    HddActive,
    NvmeActive,
    BothActive
};

struct LedEntry {
    std::string led_name;
    std::string hdd_dev;
    std::string health_color;

    std::string color_path;
    std::string brightness_path;
    std::string fault_path;

    std::optional<BlockWatcher> hdd_watcher;
    std::vector<BlockWatcher> nvme_watchers;

    std::atomic<bool> hdd_standby{false};
    bool standby_supported = true;

    int hdd_hold = 0;
    int nvme_hold = 0;
    LedMode prev_mode = LedMode::None;
    int phase = 0;

    std::string last_color;
    int last_brightness = -1;
    bool led_error_warned = false;
};

struct DaemonConfig {
    int refresh_ms = 100;
    int standby_check_s = 1;
    int invert = 1;
    int brightness = 255;
    std::string standby_color = "0 0 255";
    std::string nvme_active_color = "255 100 0";
    uint64_t nvme_min_sectors = 0;
    int nvme_hold_ticks = 2;
    int hdd_hold_ticks = 1;
    int dual_dark_gap = 0;
    std::string fault_dir = "/run/ugreen-diskiomon";
    std::vector<std::unique_ptr<LedEntry>> leds;
};

std::optional<bool> is_standby_mode(const std::string &device_path) {
    int fd = open(device_path.c_str(), O_RDONLY | O_NONBLOCK);
    if (fd == -1) {
        return std::nullopt;
    }

    unsigned char args[4] = {WIN_CHECKPOWERMODE1, 0, 0, 0};
    if (ioctl(fd, HDIO_DRIVE_CMD, args) == -1) {
        close(fd);
        return std::nullopt;
    }

    close(fd);
    return args[2] == 0x00;
}

bool write_sysfs(const std::string &path, const std::string &value) {
    std::ofstream f(path);
    if (!f.is_open()) {
        return false;
    }
    f << value << '\n';
    return f.good();
}

std::optional<std::string> read_fault_color(const std::string &fault_path) {
    std::ifstream f(fault_path);
    if (!f.is_open()) {
        return std::nullopt;
    }
    std::string line;
    std::getline(f, line);
    line = trim(line);
    if (line.empty()) {
        return std::nullopt;
    }
    return line;
}

bool load_config(const std::string &path, DaemonConfig &cfg) {
    std::ifstream f(path);
    if (!f.is_open()) {
        std::cerr << "Failed to open config file: " << path << "\n";
        return false;
    }

    std::string raw_line;
    while (std::getline(f, raw_line)) {
        std::string line = trim(raw_line);
        if (line.empty() || line[0] == '#') continue;

        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;

        const std::string key = trim(line.substr(0, eq));
        const std::string val = trim(line.substr(eq + 1));

        if (key == "refresh_ms") cfg.refresh_ms = std::max(20, std::stoi(val));
        else if (key == "standby_check_s") cfg.standby_check_s = std::max(0, std::stoi(val));
        else if (key == "invert") cfg.invert = std::stoi(val);
        else if (key == "brightness") cfg.brightness = std::min(255, std::max(1, std::stoi(val)));
        else if (key == "standby_color") cfg.standby_color = val;
        else if (key == "nvme_active_color") cfg.nvme_active_color = val;
        else if (key == "nvme_min_sectors") cfg.nvme_min_sectors = std::stoull(val);
        else if (key == "nvme_hold_ticks") cfg.nvme_hold_ticks = std::max(1, std::stoi(val));
        else if (key == "hdd_hold_ticks") cfg.hdd_hold_ticks = std::max(1, std::stoi(val));
        else if (key == "dual_dark_gap") cfg.dual_dark_gap = std::stoi(val);
        else if (key == "fault_dir") cfg.fault_dir = val;
        else if (key == "led") {
            auto parts = split(val, '|');
            if (parts.size() < 4) continue;

            auto entry = std::make_unique<LedEntry>();
            entry->led_name = trim(parts[0]);
            entry->hdd_dev = trim(parts[1]);
            const std::string nvme_list = trim(parts[2]);
            entry->health_color = trim(parts[3]);

            if (entry->led_name.empty()) continue;

            entry->color_path = "/sys/class/leds/" + entry->led_name + "/color";
            entry->brightness_path = "/sys/class/leds/" + entry->led_name + "/brightness";
            entry->fault_path = cfg.fault_dir + "/fault_" + entry->led_name;

            if (!entry->hdd_dev.empty()) {
                BlockWatcher bw;
                bw.dev_name = entry->hdd_dev;
                bw.stat_path = "/sys/block/" + entry->hdd_dev + "/stat";
                entry->hdd_watcher = std::move(bw);
            }

            if (!nvme_list.empty()) {
                for (const auto &tok : split(nvme_list, ',')) {
                    std::string dev = trim(tok);
                    if (dev.empty()) continue;
                    BlockWatcher nw;
                    nw.dev_name = dev;
                    nw.stat_path = "/sys/block/" + dev + "/stat";
                    entry->nvme_watchers.push_back(std::move(nw));
                }
            }

            if (entry->hdd_watcher.has_value() || !entry->nvme_watchers.empty()) {
                cfg.leds.push_back(std::move(entry));
            }
        }
    }

    return !cfg.leds.empty();
}

void standby_worker(DaemonConfig &cfg) {
    const int sleep_steps = std::max(1, cfg.standby_check_s * 10);

    while (g_running.load()) {
        for (auto &entry : cfg.leds) {
            if (!g_running.load()) break;
            if (entry->hdd_dev.empty() || !entry->standby_supported) continue;

            auto state = is_standby_mode("/dev/" + entry->hdd_dev);
            if (!state.has_value()) {
                std::cerr << "Disabling ATA standby checks for /dev/" << entry->hdd_dev
                          << " (ioctl unsupported or device unavailable)\n";
                entry->standby_supported = false;
                entry->hdd_standby.store(false);
                continue;
            }
            entry->hdd_standby.store(state.value());
        }

        for (int i = 0; i < sleep_steps && g_running.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

void apply_led(LedEntry &e, const std::string &desired_color, int desired_brightness) {
    bool ok = true;

    if (desired_brightness <= 0 || desired_color == "0 0 0") {
        if (e.last_brightness != 0) {
            ok = write_sysfs(e.brightness_path, "0");
            if (ok) e.last_brightness = 0;
        }
    } else {
        if (desired_color != e.last_color) {
            ok = write_sysfs(e.color_path, desired_color);
            if (ok) e.last_color = desired_color;
        }
        if (ok && e.last_brightness != desired_brightness) {
            ok = write_sysfs(e.brightness_path, std::to_string(desired_brightness));
            if (ok) e.last_brightness = desired_brightness;
        }
    }

    if (!ok && !e.led_error_warned) {
        std::cerr << "Failed writing sysfs LED state for " << e.led_name << "\n";
        e.led_error_warned = true;
    } else if (ok) {
        e.led_error_warned = false;
    }
}

} // namespace

int main(int argc, char *argv[]) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    if (argc != 3 || std::string(argv[1]) != "--config") {
        std::cerr << "Usage: " << argv[0] << " --config <daemon.conf>\n";
        return 1;
    }

    DaemonConfig cfg;
    if (!load_config(argv[2], cfg)) {
        std::cerr << "No valid LEDs configured in " << argv[2] << "\n";
        return 1;
    }

    bool has_hdd = false;
    for (const auto &e : cfg.leds) {
        if (!e->hdd_dev.empty()) {
            has_hdd = true;
            break;
        }
    }

    std::thread standby_thread;
    if (has_hdd && cfg.standby_check_s > 0) {
        standby_thread = std::thread(standby_worker, std::ref(cfg));
    }

    while (g_running.load()) {
        const auto tick_start = std::chrono::steady_clock::now();

        for (auto &entry_ptr : cfg.leds) {
            LedEntry &e = *entry_ptr;

            // 1. Fault latch overrides all normal/activity states
            if (auto fault_color = read_fault_color(e.fault_path); fault_color.has_value()) {
                e.prev_mode = LedMode::Fault;
                apply_led(e, fault_color.value(), cfg.brightness);
                continue;
            }

            // 2. Poll HDD and NVMe activity counters
            if (e.hdd_watcher.has_value()) {
                if (e.hdd_watcher->poll_active(0)) {
                    e.hdd_hold = cfg.hdd_hold_ticks;
                } else if (e.hdd_hold > 0) {
                    --e.hdd_hold;
                }
            }

            bool nvme_triggered = false;
            for (auto &nw : e.nvme_watchers) {
                if (nw.poll_active(cfg.nvme_min_sectors)) {
                    nvme_triggered = true;
                }
            }
            if (nvme_triggered) {
                e.nvme_hold = cfg.nvme_hold_ticks;
            } else if (e.nvme_hold > 0) {
                --e.nvme_hold;
            }

            const bool hdd_act = e.hdd_hold > 0;
            const bool nvme_act = e.nvme_hold > 0;

            LedMode mode = LedMode::Idle;
            if (hdd_act && nvme_act) mode = LedMode::BothActive;
            else if (nvme_act) mode = LedMode::NvmeActive;
            else if (hdd_act) mode = LedMode::HddActive;

            const bool mode_changed = (mode != e.prev_mode);
            std::string desired_color = e.health_color;
            int desired_brightness = 0;

            switch (mode) {
                case LedMode::Idle: {
                    e.phase = 0;
                    if (!e.hdd_dev.empty()) {
                        desired_color = e.hdd_standby.load() ? cfg.standby_color : e.health_color;
                        desired_brightness = (cfg.invert != 0) ? cfg.brightness : 0;
                    } else {
                        // NVMe-only bay stays off while idle
                        desired_color = cfg.nvme_active_color;
                        desired_brightness = 0;
                    }
                    break;
                }
                case LedMode::HddActive: {
                    if (mode_changed) {
                        e.phase = (cfg.invert != 0) ? 0 : 1;
                    } else {
                        e.phase = (e.phase + 1) % 2;
                    }
                    desired_color = e.health_color;
                    desired_brightness = (e.phase == 1) ? cfg.brightness : 0;
                    break;
                }
                case LedMode::NvmeActive: {
                    if (mode_changed) {
                        e.phase = 1;
                    } else {
                        e.phase = (e.phase + 1) % 2;
                    }
                    desired_color = cfg.nvme_active_color;
                    desired_brightness = (e.phase == 1) ? cfg.brightness : 0;
                    break;
                }
                case LedMode::BothActive: {
                    if (cfg.dual_dark_gap == 0) {
                        // Direct 2-phase alternation: White <-> Orange
                        if (mode_changed) {
                            const bool showing_orange =
                                (e.last_brightness > 0 && e.last_color == cfg.nvme_active_color);
                            e.phase = showing_orange ? 0 : 1;
                        } else {
                            e.phase = (e.phase + 1) % 2;
                        }
                        desired_color = (e.phase == 1) ? cfg.nvme_active_color : e.health_color;
                        desired_brightness = cfg.brightness;
                    } else {
                        // 4-phase alternation: Orange -> Off -> White -> Off
                        if (mode_changed) {
                            const bool showing_orange =
                                (e.last_brightness > 0 && e.last_color == cfg.nvme_active_color);
                            e.phase = showing_orange ? 2 : 0;
                        } else {
                            e.phase = (e.phase + 1) % 4;
                        }
                        if (e.phase == 0) {
                            desired_color = cfg.nvme_active_color;
                            desired_brightness = cfg.brightness;
                        } else if (e.phase == 2) {
                            desired_color = e.health_color;
                            desired_brightness = cfg.brightness;
                        } else {
                            desired_brightness = 0;
                        }
                    }
                    break;
                }
                default:
                    break;
            }

            e.prev_mode = mode;
            apply_led(e, desired_color, desired_brightness);
        }

        const auto elapsed = std::chrono::steady_clock::now() - tick_start;
        const auto target = std::chrono::milliseconds(cfg.refresh_ms);
        if (elapsed < target) {
            std::this_thread::sleep_for(target - elapsed);
        }
    }

    if (standby_thread.joinable()) {
        standby_thread.join();
    }

    return 0;
}
