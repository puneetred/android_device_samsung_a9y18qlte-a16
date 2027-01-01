#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>

#define LOG_TAG "power-aidl-service"

/* Platform/vendor symbols present in /system/lib64/libbinder_ndk.so */
extern void AIBinder_markVintfStability(AIBinder* binder);
extern binder_status_t AServiceManager_addService(AIBinder* binder, const char* instance);
extern bool ABinderProcess_setThreadPoolMaxThreadCount(uint32_t numThreads);
extern void ABinderProcess_startThreadPool(void);
extern void ABinderProcess_joinThreadPool(void);

static const char* kInterfaceDescriptor = "android.hardware.power.IPower";
static const char* kInstanceName = "android.hardware.power.IPower/default";
static const char* kInterfaceHashV1 = "d5bbe80a8c4df49931e8453f3138820e82dc525c";
static const int32_t kInterfaceVersionV1 = 1;

static const char* kLittleMinPath = "/sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq";
static const char* kLittleMaxPath = "/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq";
static const char* kBigMinPath = "/sys/devices/system/cpu/cpufreq/policy4/scaling_min_freq";
static const char* kBigMaxPath = "/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq";
static const char* kUfsMinPath = "/sys/class/devfreq/1da4000.ufshc/min_freq";
static const char* kUfsAvailPath = "/sys/class/devfreq/1da4000.ufshc/available_frequencies";

static char g_gpu_min_path[128] = "/sys/class/devfreq/5000000.gpu/min_freq";
static bool g_gpu_path_ready = false;

static uint32_t g_little_idle = 300000;
static uint32_t g_little_interactive = 633600;
static uint32_t g_little_sustained = 1113600;
static uint32_t g_little_interact = 1536000;
static uint32_t g_little_max = 1843200;

static uint32_t g_big_idle = 300000;
static uint32_t g_big_sustained = 1747200;
static uint32_t g_big_max = 2208000;

static uint32_t g_gpu_idle = 250000000;
static uint32_t g_gpu_interactive = 370000000;
static uint32_t g_gpu_sustained = 465000000;
static uint32_t g_gpu_max = 647000000;

static uint32_t g_ufs_idle = 50000000;
static uint32_t g_ufs_max = 200000000;

enum {
    TX_SET_MODE = FIRST_CALL_TRANSACTION + 0,
    TX_IS_MODE_SUPPORTED = FIRST_CALL_TRANSACTION + 1,
    TX_SET_BOOST = FIRST_CALL_TRANSACTION + 2,
    TX_IS_BOOST_SUPPORTED = FIRST_CALL_TRANSACTION + 3,
    TX_GET_INTERFACE_HASH = FIRST_CALL_TRANSACTION + 16777213,    /* 0x00fffffe */
    TX_GET_INTERFACE_VERSION = FIRST_CALL_TRANSACTION + 16777214, /* 0x00ffffff */
};

/* android.hardware.power.Mode v1+ */
enum {
    MODE_DOUBLE_TAP_TO_WAKE = 0,
    MODE_LOW_POWER = 1,
    MODE_SUSTAINED_PERFORMANCE = 2,
    MODE_FIXED_PERFORMANCE = 3,
    MODE_VR = 4,
    MODE_LAUNCH = 5,
    MODE_EXPENSIVE_RENDERING = 6,
    MODE_INTERACTIVE = 7,
    MODE_DEVICE_IDLE = 8,
    MODE_DISPLAY_INACTIVE = 9,
};

/* android.hardware.power.Boost v1+ */
enum {
    BOOST_INTERACTION = 0,
    BOOST_DISPLAY_UPDATE_IMMINENT = 1,
    BOOST_ML_ACC = 2,
    BOOST_AUDIO_LAUNCH = 3,
    BOOST_CAMERA_LAUNCH = 4,
    BOOST_CAMERA_SHOT = 5,
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond;
static bool g_interactive = true;
static bool g_display_inactive = false;
static bool g_low_power = false;
static bool g_sustained_perf = false;
static bool g_fixed_perf = false;
static bool g_expensive_rendering = false;
static int64_t g_interact_until_ns = 0;
static int64_t g_launch_until_ns = 0;

static uint32_t g_cur_little = 0;
static uint32_t g_cur_big = 0;
static uint32_t g_cur_gpu = 0;
static uint32_t g_cur_ufs = 0;

static int64_t now_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static bool read_sysfs_u32(const char* path, uint32_t* out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[32];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    unsigned long val = strtoul(buf, NULL, 10);
    if (val == 0 || val > UINT32_MAX) return false;
    *out = (uint32_t)val;
    return true;
}

static bool parse_freq_bounds(const char* path, uint32_t floor_min, uint32_t* out_min,
                              uint32_t* out_mid, uint32_t mid_target, uint32_t* out_max) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';

    uint32_t lo = UINT32_MAX;
    uint32_t hi = 0;
    uint32_t mid = 0;
    const char* p = buf;
    while (*p) {
        while (*p && !isdigit((unsigned char)*p)) p++;
        if (!*p) break;
        char* end = NULL;
        unsigned long v = strtoul(p, &end, 10);
        p = end;
        if (v >= floor_min && v <= UINT32_MAX) {
            uint32_t f = (uint32_t)v;
            if (f < lo) lo = f;
            if (f > hi) hi = f;
            if (f >= mid_target && (mid == 0 || f < mid)) mid = f;
        }
    }
    if (hi == 0) return false;
    if (out_min && lo != UINT32_MAX) *out_min = lo;
    if (out_mid) *out_mid = mid ? mid : hi;
    if (out_max) *out_max = hi;
    return true;
}

static void discover_caps_locked(void) {
    uint32_t v = 0;
    if (read_sysfs_u32(kLittleMaxPath, &v) && v >= 1536000) g_little_max = v;
    if (read_sysfs_u32(kBigMaxPath, &v) && v >= 1747200) g_big_max = v;
    parse_freq_bounds(kUfsAvailPath, 10000000, &g_ufs_idle, NULL, g_ufs_max, &g_ufs_max);

    static const char* const gpu_candidates[][2] = {
        { "/sys/class/kgsl/kgsl-3d0/devfreq/min_freq", "/sys/class/kgsl/kgsl-3d0/devfreq/available_frequencies" },
        { "/sys/class/devfreq/5000000.gpu/min_freq", "/sys/class/devfreq/5000000.gpu/available_frequencies" },
        { "/sys/class/devfreq/5000000.qcom,kgsl-3d0/min_freq", "/sys/class/devfreq/5000000.qcom,kgsl-3d0/available_frequencies" },
    };

    for (size_t i = 0; i < sizeof(gpu_candidates) / sizeof(gpu_candidates[0]); i++) {
        if (access(gpu_candidates[i][0], F_OK) == 0) {
            snprintf(g_gpu_min_path, sizeof(g_gpu_min_path), "%s", gpu_candidates[i][0]);
            uint32_t lo = g_gpu_idle, mid = g_gpu_sustained, hi = g_gpu_max;
            if (parse_freq_bounds(gpu_candidates[i][1], 100000000U, &lo, &mid, 370000000U, &hi)) {
                uint32_t sus = hi;
                parse_freq_bounds(gpu_candidates[i][1], 100000000U, NULL, &sus, 465000000U, NULL);
                g_gpu_idle = lo;
                g_gpu_interactive = mid;
                g_gpu_sustained = (sus >= mid) ? sus : mid;
                g_gpu_max = hi;
            }
            g_gpu_path_ready = true;
            __android_log_print(ANDROID_LOG_INFO, LOG_TAG,
                                "GPU devfreq=%s range=[%u..%u] interactive=%u sustained=%u little_max=%u big_max=%u",
                                g_gpu_min_path, g_gpu_idle, g_gpu_max, g_gpu_interactive, g_gpu_sustained,
                                g_little_max, g_big_max);
            return;
        }
    }

    DIR* d = opendir("/sys/class/devfreq");
    if (d) {
        struct dirent* ent;
        while ((ent = readdir(d)) != NULL) {
            if (strstr(ent->d_name, "gpu") || strstr(ent->d_name, "kgsl")) {
                char avail[128];
                snprintf(g_gpu_min_path, sizeof(g_gpu_min_path), "/sys/class/devfreq/%s/min_freq", ent->d_name);
                snprintf(avail, sizeof(avail), "/sys/class/devfreq/%s/available_frequencies", ent->d_name);
                if (access(g_gpu_min_path, F_OK) == 0) {
                    parse_freq_bounds(avail, 100000000U, &g_gpu_idle, &g_gpu_interactive, 370000000U, &g_gpu_max);
                    g_gpu_sustained = g_gpu_max;
                    parse_freq_bounds(avail, 100000000U, NULL, &g_gpu_sustained, 465000000U, NULL);
                    if (g_gpu_sustained < g_gpu_interactive) g_gpu_sustained = g_gpu_interactive;
                    g_gpu_path_ready = true;
                    break;
                }
            }
        }
        closedir(d);
    }
}

static void write_sysfs_u32(const char* path, uint32_t val, uint32_t* cache) {
    if (*cache == val) return;
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[24];
    int len = snprintf(buf, sizeof(buf), "%u", val);
    if (len > 0) {
        ssize_t n = write(fd, buf, (size_t)len);
        if (n == len) *cache = val;
    }
    close(fd);
}

static void apply_floors_locked(int64_t now_ns) {
    if (!g_gpu_path_ready) {
        discover_caps_locked();
    }

    uint32_t little = g_little_idle;
    uint32_t big = g_big_idle;
    uint32_t gpu = g_gpu_idle;
    uint32_t ufs = g_ufs_idle;

    if (g_interactive && !g_display_inactive) {
        if (!g_low_power) {
            little = g_little_interactive;
            gpu = g_gpu_interactive;
        }
        if (g_sustained_perf) {
            if (little < g_little_sustained) little = g_little_sustained;
            if (big < g_big_sustained) big = g_big_sustained;
            if (gpu < g_gpu_sustained) gpu = g_gpu_sustained;
        }
        if (now_ns < g_interact_until_ns) {
            if (little < g_little_interact) little = g_little_interact;
            if (big < g_big_max) big = g_big_max;
            if (gpu < g_gpu_max) gpu = g_gpu_max;
            if (ufs < g_ufs_max) ufs = g_ufs_max;
        }
        if (now_ns < g_launch_until_ns || g_fixed_perf) {
            if (little < g_little_max) little = g_little_max;
            if (big < g_big_max) big = g_big_max;
            if (gpu < g_gpu_max) gpu = g_gpu_max;
            if (ufs < g_ufs_max) ufs = g_ufs_max;
        } else if (g_expensive_rendering) {
            if (gpu < g_gpu_max) gpu = g_gpu_max;
        }
    } else {
        g_interact_until_ns = 0;
        g_launch_until_ns = 0;
    }

    write_sysfs_u32(kLittleMinPath, little, &g_cur_little);
    write_sysfs_u32(kBigMinPath, big, &g_cur_big);
    write_sysfs_u32(g_gpu_min_path, gpu, &g_cur_gpu);
    write_sysfs_u32(kUfsMinPath, ufs, &g_cur_ufs);
}

static void* timer_worker(void* arg) {
    (void)arg;
    pthread_mutex_lock(&g_lock);
    for (;;) {
        int64_t now = now_mono_ns();
        if (g_interact_until_ns && now >= g_interact_until_ns) g_interact_until_ns = 0;
        if (g_launch_until_ns && now >= g_launch_until_ns) g_launch_until_ns = 0;
        apply_floors_locked(now);

        int64_t next_ns = 0;
        if (g_interact_until_ns > now) next_ns = g_interact_until_ns;
        if (g_launch_until_ns > now && (next_ns == 0 || g_launch_until_ns < next_ns)) {
            next_ns = g_launch_until_ns;
        }
        if (next_ns > now) {
            struct timespec ts;
            ts.tv_sec = (time_t)(next_ns / 1000000000LL);
            ts.tv_nsec = (long)(next_ns % 1000000000LL);
            pthread_cond_timedwait(&g_cond, &g_lock, &ts);
        } else {
            pthread_cond_wait(&g_cond, &g_lock);
        }
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void init_timer_worker(void) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_cond, &attr);
    pthread_condattr_destroy(&attr);

    pthread_t th;
    pthread_create(&th, NULL, timer_worker, NULL);
    pthread_detach(th);
}

static bool is_mode_supported(int32_t mode) {
    switch (mode) {
        case MODE_LOW_POWER:
        case MODE_SUSTAINED_PERFORMANCE:
        case MODE_FIXED_PERFORMANCE:
        case MODE_LAUNCH:
        case MODE_EXPENSIVE_RENDERING:
        case MODE_INTERACTIVE:
        case MODE_DISPLAY_INACTIVE:
            return true;
        default:
            return false;
    }
}

static bool is_boost_supported(int32_t boost) {
    switch (boost) {
        case BOOST_INTERACTION:
        case BOOST_DISPLAY_UPDATE_IMMINENT:
        case BOOST_ML_ACC:
        case BOOST_AUDIO_LAUNCH:
        case BOOST_CAMERA_LAUNCH:
        case BOOST_CAMERA_SHOT:
            return true;
        default:
            return false;
    }
}

static void* onCreate(void* args) {
    return args ? args : (void*)1;
}

static void onDestroy(void* userData) {
    (void)userData;
}

static binder_status_t writeOkStatus(AParcel* out) {
    AStatus* st = AStatus_newOk();
    binder_status_t ret = AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
    return ret;
}

static binder_status_t onTransact(AIBinder* binder, transaction_code_t code,
                                  const AParcel* in, AParcel* out) {
    (void)binder;
    binder_status_t ret = STATUS_OK;

    switch (code) {
        case TX_SET_MODE: {
            int32_t mode = 0;
            bool enabled = false;
            ret = AParcel_readInt32(in, &mode);
            if (ret != STATUS_OK) return ret;
            ret = AParcel_readBool(in, &enabled);
            if (ret != STATUS_OK) return ret;

            pthread_mutex_lock(&g_lock);
            int64_t now = now_mono_ns();
            switch (mode) {
                case MODE_INTERACTIVE:
                    g_interactive = enabled;
                    if (enabled) {
                        int64_t wake_until = now + 500000000LL;
                        if (wake_until > g_interact_until_ns) g_interact_until_ns = wake_until;
                    }
                    break;
                case MODE_DISPLAY_INACTIVE:
                    g_display_inactive = enabled;
                    break;
                case MODE_LOW_POWER:
                    g_low_power = enabled;
                    break;
                case MODE_SUSTAINED_PERFORMANCE:
                    g_sustained_perf = enabled;
                    break;
                case MODE_FIXED_PERFORMANCE:
                    g_fixed_perf = enabled;
                    break;
                case MODE_EXPENSIVE_RENDERING:
                    g_expensive_rendering = enabled;
                    break;
                case MODE_LAUNCH:
                    g_launch_until_ns = enabled ? (now + 4000000000LL) : 0;
                    break;
                default:
                    break;
            }
            apply_floors_locked(now);
            pthread_cond_signal(&g_cond);
            pthread_mutex_unlock(&g_lock);
            return STATUS_OK;
        }
        case TX_IS_MODE_SUPPORTED: {
            int32_t mode = 0;
            ret = AParcel_readInt32(in, &mode);
            if (ret != STATUS_OK) return ret;
            ret = writeOkStatus(out);
            if (ret != STATUS_OK) return ret;
            return AParcel_writeBool(out, is_mode_supported(mode));
        }
        case TX_SET_BOOST: {
            int32_t boost = 0;
            int32_t durationMs = 0;
            ret = AParcel_readInt32(in, &boost);
            if (ret != STATUS_OK) return ret;
            ret = AParcel_readInt32(in, &durationMs);
            if (ret != STATUS_OK) return ret;

            if (is_boost_supported(boost)) {
                int64_t dur = durationMs;
                if (dur <= 0) dur = 250;
                if ((boost == BOOST_INTERACTION || boost == BOOST_DISPLAY_UPDATE_IMMINENT) && dur < 1000) {
                    dur = 1000;
                }
                if (dur > 1500) dur = 1500;
                int64_t now = now_mono_ns();
                int64_t until = now + dur * 1000000LL;

                pthread_mutex_lock(&g_lock);
                if (boost == BOOST_CAMERA_LAUNCH) {
                    if (until > g_launch_until_ns) g_launch_until_ns = until;
                } else {
                    if (until > g_interact_until_ns) g_interact_until_ns = until;
                }
                apply_floors_locked(now);
                pthread_cond_signal(&g_cond);
                pthread_mutex_unlock(&g_lock);
            }
            return STATUS_OK;
        }
        case TX_IS_BOOST_SUPPORTED: {
            int32_t boost = 0;
            ret = AParcel_readInt32(in, &boost);
            if (ret != STATUS_OK) return ret;
            ret = writeOkStatus(out);
            if (ret != STATUS_OK) return ret;
            return AParcel_writeBool(out, is_boost_supported(boost));
        }
        case TX_GET_INTERFACE_VERSION: {
            ret = writeOkStatus(out);
            if (ret != STATUS_OK) return ret;
            return AParcel_writeInt32(out, kInterfaceVersionV1);
        }
        case TX_GET_INTERFACE_HASH: {
            ret = writeOkStatus(out);
            if (ret != STATUS_OK) return ret;
            return AParcel_writeString(out, kInterfaceHashV1, (int32_t)strlen(kInterfaceHashV1));
        }
        default:
            return STATUS_UNKNOWN_TRANSACTION;
    }
}

int main(void) {
    init_timer_worker();

    pthread_mutex_lock(&g_lock);
    discover_caps_locked();
    apply_floors_locked(now_mono_ns());
    pthread_mutex_unlock(&g_lock);

    ABinderProcess_setThreadPoolMaxThreadCount(0);
    ABinderProcess_startThreadPool();

    AIBinder_Class* clazz = AIBinder_Class_define(
            kInterfaceDescriptor, onCreate, onDestroy, onTransact);
    if (!clazz) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "AIBinder_Class_define failed");
        return 1;
    }

    AIBinder* binder = AIBinder_new(clazz, NULL);
    if (!binder) {
        __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, "AIBinder_new failed");
        return 1;
    }

    AIBinder_markVintfStability(binder);

    binder_status_t st = AServiceManager_addService(binder, kInstanceName);
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG,
                        "Registered %s (v%d) with cpufreq/devfreq boosts: status=%d",
                        kInstanceName, kInterfaceVersionV1, st);
    if (st != STATUS_OK) {
        AIBinder_decStrong(binder);
        return 1;
    }

    ABinderProcess_joinThreadPool();
    AIBinder_decStrong(binder);
    return 0;
}
