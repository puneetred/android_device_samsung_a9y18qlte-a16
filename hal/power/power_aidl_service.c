#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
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
static const char* kBigMinPath = "/sys/devices/system/cpu/cpufreq/policy1/scaling_min_freq";
static const char* kGpuMinPath = "/sys/class/devfreq/5000000.gpu/min_freq";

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
static bool g_fixed_perf = false;
static bool g_expensive_rendering = false;
static int64_t g_interact_until_ns = 0;
static int64_t g_launch_until_ns = 0;

static uint32_t g_cur_little = 0;
static uint32_t g_cur_big = 0;
static uint32_t g_cur_gpu = 0;

static int64_t now_mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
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
    uint32_t little = 300000;
    uint32_t big = 300000;
    uint32_t gpu = 160000000;

    if (g_interactive && !g_display_inactive) {
        if (!g_low_power) {
            little = 633600;
            gpu = 266000000;
        }
        if (now_ns < g_interact_until_ns) {
            if (little < 1536000) little = 1536000;
            if (big < 2208000) big = 2208000;
            if (gpu < 588000000) gpu = 588000000;
        }
        if (now_ns < g_launch_until_ns || g_fixed_perf) {
            if (little < 1747200) little = 1747200;
            if (big < 2208000) big = 2208000;
            if (gpu < 588000000) gpu = 588000000;
        } else if (g_expensive_rendering) {
            if (gpu < 588000000) gpu = 588000000;
        }
    } else {
        g_interact_until_ns = 0;
        g_launch_until_ns = 0;
    }

    write_sysfs_u32(kLittleMinPath, little, &g_cur_little);
    write_sysfs_u32(kBigMinPath, big, &g_cur_big);
    write_sysfs_u32(kGpuMinPath, gpu, &g_cur_gpu);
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
        case BOOST_AUDIO_LAUNCH:
        case BOOST_CAMERA_LAUNCH:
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
                if ((boost == BOOST_INTERACTION || boost == BOOST_DISPLAY_UPDATE_IMMINENT) && dur < 800) {
                    dur = 800;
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
