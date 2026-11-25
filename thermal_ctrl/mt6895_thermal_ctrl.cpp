/*
 * SPDX-FileCopyrightText: 2026 The uwuAOSP Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "mt6895_thermal_ctrl"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <string>
#include <vector>

#include <log/log.h>

namespace {

constexpr char kPropLittleCoresOnline[] = "persist.vendor.mt6895_thermal.cpu_little_online";
constexpr char kPropForcePeak[] = "persist.vendor.mt6895_thermal.cpu_peak";
constexpr char kPropMiThermald[] = "persist.vendor.mt6895_thermal.mi_thermald";
constexpr char kPropBootCompleted[] = "sys.boot_completed";
constexpr char kInitSvcThermalHal[] = "init.svc.vendor.thermal-hal";

constexpr char kCpuRoot[] = "/sys/devices/system/cpu";
constexpr char kPolicyGlob[] = "/sys/devices/system/cpu/cpufreq/policy*";

constexpr int kLittleCores = 4;
constexpr int kTotalCores = 8;
constexpr useconds_t kPollIntervalUs = 1000 * 1000;
constexpr useconds_t kBootSettleUs = 5 * 1000 * 1000;

volatile sig_atomic_t gShouldExit = 0;

void SignalHandler(int) {
    gShouldExit = 1;
}

bool GetBoolProperty(const char* name, bool defaultValue) {
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get(name, value) <= 0) {
        return defaultValue;
    }
    return strcmp(value, "0") != 0 && strcmp(value, "false") != 0;
}

// The Mediatek thermal HAL enumerates every CPU while initializing and aborts
// with "ThermalHAL could not be initialized properly" if the little cores are
// already offline at that point, which leaves the device stuck in boot. Only
// touch hotplug / cpufreq once the system has booted and the HAL has started.
bool CpuControlAllowed() {
    if (!GetBoolProperty(kPropBootCompleted, false)) {
        return false;
    }
    char state[PROP_VALUE_MAX] = {};
    if (__system_property_get(kInitSvcThermalHal, state) > 0) {
        // If init knows the service, require it to be up again (it aborts when
        // the little cores are offline during its initialization).
        return strcmp(state, "running") == 0;
    }
    // Some vendor rc setups start the HAL through a different path; boot
    // completion is then the best signal we have.
    return true;
}

bool ReadLine(const std::string& path, std::string* value) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    char buffer[64];
    ssize_t size = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (size <= 0) {
        return false;
    }
    buffer[size] = '\0';
    std::string result(buffer);
    while (!result.empty() &&
           (result.back() == '\n' || result.back() == '\r' || result.back() == ' ')) {
        result.pop_back();
    }
    *value = std::move(result);
    return true;
}

bool WriteLine(const std::string& path, const std::string& value) {
    int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    ssize_t size = write(fd, value.c_str(), value.size());
    const int savedErrno = errno;
    close(fd);
    errno = savedErrno;
    return size == static_cast<ssize_t>(value.size());
}

std::string CpuNode(int cpu, const char* node) {
    return std::string(kCpuRoot) + "/cpu" + std::to_string(cpu) + "/" + node;
}

bool IsCpuOnline(int cpu) {
    std::string value;
    if (!ReadLine(CpuNode(cpu, "online"), &value)) {
        // Older kernels do not expose an "online" node for the boot CPU.
        return true;
    }
    return value != "0";
}

bool SetCpuOnline(int cpu, bool online) {
    if (!WriteLine(CpuNode(cpu, "online"), online ? "1" : "0")) {
        ALOGE("Failed to set cpu%d online=%d: %s", cpu, online ? 1 : 0, strerror(errno));
        return false;
    }
    return true;
}

bool ApplyGovernor(int cpu, const std::string& governor) {
    const std::string path = CpuNode(cpu, "cpufreq/scaling_governor");
    std::string current;
    if (ReadLine(path, &current) && current == governor) {
        return true;
    }
    if (!WriteLine(path, governor)) {
        ALOGE("Failed to set cpu%d governor=%s: %s", cpu, governor.c_str(), strerror(errno));
        return false;
    }
    return true;
}

std::vector<std::string> PolicyDirs() {
    glob_t globs = {};
    std::vector<std::string> dirs;
    if (glob(kPolicyGlob, 0, nullptr, &globs) == 0) {
        dirs.reserve(globs.gl_pathc);
        for (size_t i = 0; i < globs.gl_pathc; i++) {
            dirs.emplace_back(globs.gl_pathv[i]);
        }
    }
    globfree(&globs);
    return dirs;
}

// mi_thermald lowers scaling_max_freq while it is running. Once it has been
// disabled we bring the limits back to the hardware maximum. Writes to an
// offline policy fail and the stored limit survives an offline/online cycle,
// so keep retrying until every policy has been restored.
bool gRestoreMaxFreq = false;

void RestoreMaxFreq() {
    bool done = true;
    for (const auto& policy : PolicyDirs()) {
        std::string hardwareMax;
        if (!ReadLine(policy + "/cpuinfo_max_freq", &hardwareMax)) {
            continue;
        }
        std::string currentMax;
        if (ReadLine(policy + "/scaling_max_freq", &currentMax) && currentMax == hardwareMax) {
            continue;
        }
        if (!WriteLine(policy + "/scaling_max_freq", hardwareMax)) {
            done = false;
            continue;
        }
        ALOGI("Restored %s max frequency to %s", policy.c_str(), hardwareMax.c_str());
    }
    gRestoreMaxFreq = !done;
}

void RestoreDefaults() {
    for (int cpu = 0; cpu < kTotalCores; cpu++) {
        if (!IsCpuOnline(cpu)) {
            SetCpuOnline(cpu, true);
        }
    }
    for (int cpu = 0; cpu < kTotalCores; cpu++) {
        ApplyGovernor(cpu, "schedutil");
    }
}

}  // namespace

int main() {
    signal(SIGTERM, SignalHandler);
    signal(SIGINT, SignalHandler);

    // Keep this thread away from the little cores it may take offline.
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    for (int cpu = kLittleCores; cpu < kTotalCores; cpu++) {
        CPU_SET(cpu, &cpuset);
    }
    if (sched_setaffinity(0, sizeof(cpuset), &cpuset) != 0) {
        ALOGW("Failed to restrict affinity to the big cores: %s", strerror(errno));
    }

    ALOGI("Waiting for boot to complete and vendor.thermal-hal to start");
    while (!gShouldExit && !CpuControlAllowed()) {
        usleep(500 * 1000);
    }
    if (gShouldExit) {
        return 0;
    }
    // Let the thermal HAL finish its startup before changing the CPU topology.
    for (int i = 0; i < static_cast<int>(kBootSettleUs / (500 * 1000)) && !gShouldExit; i++) {
        usleep(500 * 1000);
    }
    if (gShouldExit) {
        return 0;
    }

    bool littleCoresOnline = GetBoolProperty(kPropLittleCoresOnline, false);
    bool forcePeak = GetBoolProperty(kPropForcePeak, false);
    bool miThermald = GetBoolProperty(kPropMiThermald, false);
    ALOGI("Started: little_online=%d peak=%d mi_thermald=%d", littleCoresOnline ? 1 : 0,
          forcePeak ? 1 : 0, miThermald ? 1 : 0);

    while (!gShouldExit) {
        if (!CpuControlAllowed()) {
            // Fail safe: never leave the little cores offline while the thermal
            // HAL (or boot) is not ready, otherwise it will keep aborting.
            for (int cpu = 0; cpu < kLittleCores; cpu++) {
                if (!IsCpuOnline(cpu)) {
                    SetCpuOnline(cpu, true);
                }
            }
            usleep(kPollIntervalUs);
            continue;
        }

        const bool newLittleCoresOnline = GetBoolProperty(kPropLittleCoresOnline, false);
        const bool newForcePeak = GetBoolProperty(kPropForcePeak, false);
        const bool newMiThermald = GetBoolProperty(kPropMiThermald, false);

        if (newLittleCoresOnline != littleCoresOnline) {
            ALOGI("Little cores online: %d -> %d", littleCoresOnline ? 1 : 0,
                  newLittleCoresOnline ? 1 : 0);
            littleCoresOnline = newLittleCoresOnline;
        }
        if (newForcePeak != forcePeak) {
            ALOGI("Force peak: %d -> %d", forcePeak ? 1 : 0, newForcePeak ? 1 : 0);
            forcePeak = newForcePeak;
        }
        if (newMiThermald != miThermald) {
            ALOGI("mi_thermald: %d -> %d", miThermald ? 1 : 0, newMiThermald ? 1 : 0);
            if (miThermald && !newMiThermald) {
                // mi_thermald exited, undo its frequency limits.
                gRestoreMaxFreq = true;
            } else if (newMiThermald) {
                gRestoreMaxFreq = false;
            }
            miThermald = newMiThermald;
        }

        const std::string governor = forcePeak ? "performance" : "schedutil";

        for (int cpu = 0; cpu < kTotalCores; cpu++) {
            const bool wantedOnline = (cpu < kLittleCores) ? littleCoresOnline : true;
            if (IsCpuOnline(cpu) != wantedOnline) {
                SetCpuOnline(cpu, wantedOnline);
            }
        }

        for (int cpu = 0; cpu < kTotalCores; cpu++) {
            if (IsCpuOnline(cpu)) {
                ApplyGovernor(cpu, governor);
            }
        }

        if (!miThermald && gRestoreMaxFreq) {
            RestoreMaxFreq();
        }

        usleep(kPollIntervalUs);
    }

    ALOGI("Exiting, restoring CPU defaults");
    RestoreDefaults();
    return 0;
}
