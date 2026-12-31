/*
 * Minimal standalone C AIDL Audio HAL (V3 wire-compatible with Android 16 GSI)
 * Registers:
 *   - android.hardware.audio.core.IConfig/default
 *   - android.hardware.audio.core.IModule/default
 *   - android.hardware.audio.effect.IFactory/default
 *
 * Exposes Speaker (OUT_SPEAKER=140), primary-out (PRIMARY), Built-In Mic (IN_MICROPHONE=10),
 * and primary-in over memfd-backed FMQs so AudioPolicyManager / AudioFlinger
 * initialize cleanly with zero -19 spin while no mainline kernel ASoC codec exists.
 */

#define _GNU_SOURCE
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/log.h>
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define LOG_TAG "a9_audio_aidl"
#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

/* External symbols in A16 /system/lib64/libbinder_ndk.so */
extern binder_status_t AServiceManager_addService(AIBinder* binder, const char* instance);
extern void AIBinder_markVintfStability(AIBinder* binder);
extern void ABinderProcess_setThreadPoolMaxThreadCount(uint32_t numThreads);
extern void ABinderProcess_startThreadPool(void);
extern void ABinderProcess_joinThreadPool(void);

#define CORE_IFACE_VERSION 3
#define CORE_IFACE_HASH "afe48eb8c7a7bb735723924a74ed31e0368f57bd"
#define EFFECT_IFACE_VERSION 3
#define EFFECT_IFACE_HASH "bfeb16c941085370dc6b68bcd7aec2dbb9435f49"

#define TX_GET_INTERFACE_VERSION 0x00ffffffU
#define TX_GET_INTERFACE_HASH    0x00fffffeU

/* Core AIDL constants verified against android.media.audio.common.types-V5 & conv */
#define AUDIO_DEVICE_TYPE_IN_MICROPHONE 10
#define AUDIO_DEVICE_TYPE_OUT_SPEAKER   140

#define AUDIO_FORMAT_TYPE_PCM 1
#define AUDIO_FORMAT_PCM_16_BIT 1

#define AUDIO_CHANNEL_LAYOUT_TAG_MASK 2
#define AUDIO_CHANNEL_LAYOUT_MONO   1
#define AUDIO_CHANNEL_LAYOUT_STEREO 3

#define AUDIO_IO_FLAGS_TAG_INPUT  0
#define AUDIO_IO_FLAGS_TAG_OUTPUT 1
#define AUDIO_OUTPUT_FLAG_PRIMARY     (1 << 1)
#define AUDIO_OUTPUT_FLAG_FAST        (1 << 2)
#define AUDIO_OUTPUT_FLAG_DEEP_BUFFER (1 << 3)

#define AUDIO_PORT_EXT_DEVICE 1
#define AUDIO_PORT_EXT_MIX    2

#define PORT_SPEAKER_ID     1
#define PORT_PRIMARY_OUT_ID 2
#define PORT_MIC_ID         3
#define PORT_PRIMARY_IN_ID  4
#define PORT_FAST_OUT_ID    5

/* StreamDescriptor::Command tags (verified in libaudiohal@aidl.so) */
#define CMD_TAG_HAL_RESERVED_EXIT 0
#define CMD_TAG_GET_STATUS        1
#define CMD_TAG_START             2
#define CMD_TAG_BURST             3 /* int32 fmqByteCount */
#define CMD_TAG_DRAIN             4
#define CMD_TAG_STANDBY           5
#define CMD_TAG_PAUSE             6
#define CMD_TAG_FLUSH             7

/* StreamDescriptor::State (verified in libaudiohal_aidl.so) */
#define STREAM_STATE_STANDBY      1
#define STREAM_STATE_IDLE         2
#define STREAM_STATE_ACTIVE       3
#define STREAM_STATE_PAUSED       4
#define STREAM_STATE_DRAINING     5

/* FMQ EventFlag bits verified in StreamHalAidl::sendCommand */
#define FMQ_NOT_FULL  1U /* readNotification */
#define FMQ_NOT_EMPTY 2U /* writeNotification */

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static int32_t g_next_config_id = 100;
static int32_t g_next_patch_id = 200;
static int32_t g_next_hw_av_sync = 1;
static bool g_master_mute = false;
static float g_master_volume = 1.0f;
static bool g_mic_mute = false;

typedef struct {
    int32_t id;
    int32_t port_id;
    int32_t sample_rate;
    int32_t channel_mask;
    bool is_output;
    bool is_device;
    int32_t device_type;
    int32_t mix_handle;
    int32_t flags_mask;
} AudioPortCfgState;

typedef struct {
    int32_t id;
    int32_t src_ids[8];
    int32_t src_count;
    int32_t sink_ids[8];
    int32_t sink_count;
    int32_t latency_ms;
} AudioPatchState;

#define MAX_CFGS 16
#define MAX_PATCHES 16
static AudioPortCfgState g_cfgs[MAX_CFGS];
static int32_t g_num_cfgs = 0;
static AudioPatchState g_patches[MAX_PATCHES];
static int32_t g_num_patches = 0;

/* ---------------- Parcel helpers ---------------- */

typedef struct {
    int32_t start_pos;
} ParcelScope;

static binder_status_t begin_parcelable(AParcel* p, ParcelScope* s) {
    s->start_pos = AParcel_getDataPosition(p);
    return AParcel_writeInt32(p, 0);
}

static binder_status_t end_parcelable(AParcel* p, const ParcelScope* s) {
    int32_t end_pos = AParcel_getDataPosition(p);
    binder_status_t st = AParcel_setDataPosition(p, s->start_pos);
    if (st != STATUS_OK) return st;
    st = AParcel_writeInt32(p, end_pos - s->start_pos);
    if (st != STATUS_OK) return st;
    return AParcel_setDataPosition(p, end_pos);
}

static binder_status_t write_cstr(AParcel* p, const char* s) {
    if (!s) return AParcel_writeString(p, NULL, -1);
    return AParcel_writeString(p, s, (int32_t)strlen(s));
}

static binder_status_t write_wrapped_int32(AParcel* p, int32_t val) {
    ParcelScope s;
    binder_status_t st = begin_parcelable(p, &s);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, val);
    if (st == STATUS_OK) st = end_parcelable(p, &s);
    return st;
}

static binder_status_t write_audio_format(AParcel* p) {
    ParcelScope s;
    binder_status_t st = begin_parcelable(p, &s);
    if (st == STATUS_OK) st = AParcel_writeByte(p, AUDIO_FORMAT_TYPE_PCM);
    if (st == STATUS_OK) st = AParcel_writeByte(p, AUDIO_FORMAT_PCM_16_BIT);
    if (st == STATUS_OK) st = write_cstr(p, "");
    if (st == STATUS_OK) st = end_parcelable(p, &s);
    return st;
}

static binder_status_t write_channel_layout_elem(AParcel* p, const void* arrayData, size_t index) {
    const int32_t* masks = (const int32_t*)arrayData;
    binder_status_t st = AParcel_writeInt32(p, 1); /* non-null union */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, AUDIO_CHANNEL_LAYOUT_TAG_MASK);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, masks[index]);
    return st;
}

typedef struct {
    const int32_t* ch_masks;
    size_t num_ch_masks;
    const int32_t* sample_rates;
    size_t num_sample_rates;
} SimpleProfileSpec;

static const int32_t g_out_ch_masks[] = { AUDIO_CHANNEL_LAYOUT_STEREO };
static const int32_t g_out_sample_rates[] = { 48000 };
static const int32_t g_in_ch_masks[] = { AUDIO_CHANNEL_LAYOUT_MONO, AUDIO_CHANNEL_LAYOUT_STEREO };
static const int32_t g_in_sample_rates[] = { 8000, 16000, 44100, 48000 };

static binder_status_t write_audio_profile_elem(AParcel* p, const void* arrayData, size_t index) {
    const SimpleProfileSpec* sp = &((const SimpleProfileSpec*)arrayData)[index];
    binder_status_t st = AParcel_writeInt32(p, 1); /* non-null element */
    if (st != STATUS_OK) return st;

    ParcelScope s;
    st = begin_parcelable(p, &s);
    if (st == STATUS_OK) st = write_cstr(p, "");
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* format non-null */
    if (st == STATUS_OK) st = write_audio_format(p);
    if (st == STATUS_OK) st = AParcel_writeParcelableArray(p, sp->ch_masks, sp->num_ch_masks, write_channel_layout_elem);
    if (st == STATUS_OK) st = AParcel_writeInt32Array(p, sp->sample_rates, (int32_t)sp->num_sample_rates);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 0); /* AudioEncapsulationType::NONE */
    if (st == STATUS_OK) st = end_parcelable(p, &s);
    return st;
}

static binder_status_t write_empty_elem(AParcel* p, const void* arrayData, size_t index) {
    (void)p; (void)arrayData; (void)index;
    return STATUS_OK;
}

static binder_status_t write_audio_device(AParcel* p, int32_t dev_type) {
    ParcelScope s_dev, s_desc;
    binder_status_t st = begin_parcelable(p, &s_dev);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* type non-null */
    if (st == STATUS_OK) st = begin_parcelable(p, &s_desc);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, dev_type);
    if (st == STATUS_OK) st = write_cstr(p, "");
    if (st == STATUS_OK) st = end_parcelable(p, &s_desc);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* address union non-null */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 0); /* address.id tag */
    if (st == STATUS_OK) st = write_cstr(p, dev_type == AUDIO_DEVICE_TYPE_IN_MICROPHONE ? "bottom" : ""); /* address.id string */
    if (st == STATUS_OK) st = end_parcelable(p, &s_dev);
    return st;
}

static binder_status_t write_audio_port_device_ext(AParcel* p, int32_t dev_type) {
    ParcelScope s;
    binder_status_t st = begin_parcelable(p, &s);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* device non-null */
    if (st == STATUS_OK) st = write_audio_device(p, dev_type);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 0); /* flags */
    if (st == STATUS_OK) st = AParcel_writeParcelableArray(p, NULL, 0, write_empty_elem); /* encodedFormats */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 0); /* encapsulationModes */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 0); /* encapsulationCapabilities */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 0); /* null speakerLayout */
    if (st == STATUS_OK) st = end_parcelable(p, &s);
    return st;
}

static binder_status_t write_audio_port_mix_ext(AParcel* p, int32_t handle, int32_t is_output) {
    ParcelScope s;
    binder_status_t st = begin_parcelable(p, &s);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, handle);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* usecase union non-null */
    if (st == STATUS_OK) {
        if (is_output) {
            st = AParcel_writeInt32(p, 1); /* tag: stream */
            if (st == STATUS_OK) st = AParcel_writeInt32(p, 3); /* MUSIC = 3 */
        } else {
            st = AParcel_writeInt32(p, 2); /* tag: source */
            if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* MIC = 1 */
        }
    }
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 2);  /* maxOpenStreamCount */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 2);  /* maxActiveStreamCount */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 0);  /* recommendedMuteDurationMs */
    if (st == STATUS_OK) st = end_parcelable(p, &s);
    return st;
}

typedef struct {
    int32_t id;
    const char* name;
    int32_t sample_rate;
    int32_t channel_mask;
    bool is_output;
    int32_t flags_mask;
    bool is_device;
    int32_t dev_type;
    int32_t mix_handle;
} PortDef;

static const PortDef g_ports[] = {
    { PORT_SPEAKER_ID, "Speaker", 48000, AUDIO_CHANNEL_LAYOUT_STEREO,
      true, 0, true, AUDIO_DEVICE_TYPE_OUT_SPEAKER, 0 },
    { PORT_PRIMARY_OUT_ID, "primary-out", 48000, AUDIO_CHANNEL_LAYOUT_STEREO,
      true, AUDIO_OUTPUT_FLAG_PRIMARY | AUDIO_OUTPUT_FLAG_DEEP_BUFFER, false, 0, PORT_PRIMARY_OUT_ID },
    { PORT_FAST_OUT_ID, "fast", 48000, AUDIO_CHANNEL_LAYOUT_STEREO,
      true, AUDIO_OUTPUT_FLAG_FAST, false, 0, PORT_FAST_OUT_ID },
    { PORT_MIC_ID, "Built-In Mic", 48000, AUDIO_CHANNEL_LAYOUT_MONO,
      false, 0, true, AUDIO_DEVICE_TYPE_IN_MICROPHONE, 0 },
    { PORT_PRIMARY_IN_ID, "primary-in", 48000, AUDIO_CHANNEL_LAYOUT_MONO,
      false, 0, false, 0, PORT_PRIMARY_IN_ID },
};
#define NUM_PORTS (sizeof(g_ports) / sizeof(g_ports[0]))

static binder_status_t write_audio_port(AParcel* p, const PortDef* pd) {
    ParcelScope s;
    SimpleProfileSpec prof;
    if (pd->is_output) {
        prof.ch_masks = g_out_ch_masks;
        prof.num_ch_masks = sizeof(g_out_ch_masks) / sizeof(g_out_ch_masks[0]);
        prof.sample_rates = g_out_sample_rates;
        prof.num_sample_rates = sizeof(g_out_sample_rates) / sizeof(g_out_sample_rates[0]);
    } else {
        prof.ch_masks = g_in_ch_masks;
        prof.num_ch_masks = sizeof(g_in_ch_masks) / sizeof(g_in_ch_masks[0]);
        prof.sample_rates = g_in_sample_rates;
        prof.num_sample_rates = sizeof(g_in_sample_rates) / sizeof(g_in_sample_rates[0]);
    }
    binder_status_t st = begin_parcelable(p, &s);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, pd->id);
    if (st == STATUS_OK) st = write_cstr(p, pd->name);
    if (st == STATUS_OK) st = AParcel_writeParcelableArray(p, &prof, 1, write_audio_profile_elem);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* flags non-null */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, pd->is_output ? AUDIO_IO_FLAGS_TAG_OUTPUT : AUDIO_IO_FLAGS_TAG_INPUT);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, pd->flags_mask);
    if (st == STATUS_OK) st = AParcel_writeParcelableArray(p, NULL, 0, write_empty_elem); /* extraAudioDescriptors */
    if (st == STATUS_OK) st = AParcel_writeParcelableArray(p, NULL, 0, write_empty_elem); /* gains */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* ext union non-null */
    if (st == STATUS_OK) {
        if (pd->is_device) {
            st = AParcel_writeInt32(p, AUDIO_PORT_EXT_DEVICE);
            if (st == STATUS_OK) st = AParcel_writeInt32(p, 1);
            if (st == STATUS_OK) st = write_audio_port_device_ext(p, pd->dev_type);
        } else {
            st = AParcel_writeInt32(p, AUDIO_PORT_EXT_MIX);
            if (st == STATUS_OK) st = AParcel_writeInt32(p, 1);
            if (st == STATUS_OK) st = write_audio_port_mix_ext(p, pd->mix_handle, pd->is_output ? 1 : 0);
        }
    }
    if (st == STATUS_OK) st = end_parcelable(p, &s);
    return st;
}

static binder_status_t write_audio_port_elem(AParcel* p, const void* arrayData, size_t index) {
    const PortDef* arr = (const PortDef*)arrayData;
    binder_status_t st = AParcel_writeInt32(p, 1);
    if (st == STATUS_OK) st = write_audio_port(p, &arr[index]);
    return st;
}

typedef struct {
    int32_t src_id;
    int32_t sink_id;
} RouteDef;

static const RouteDef g_routes[] = {
    { PORT_PRIMARY_OUT_ID, PORT_SPEAKER_ID },
    { PORT_FAST_OUT_ID, PORT_SPEAKER_ID },
    { PORT_MIC_ID, PORT_PRIMARY_IN_ID },
};
#define NUM_ROUTES (sizeof(g_routes) / sizeof(g_routes[0]))

static binder_status_t write_route_elem(AParcel* p, const void* arrayData, size_t index) {
    const RouteDef* rd = &((const RouteDef*)arrayData)[index];
    binder_status_t st = AParcel_writeInt32(p, 1);
    if (st != STATUS_OK) return st;
    ParcelScope s;
    st = begin_parcelable(p, &s);
    if (st == STATUS_OK) st = AParcel_writeInt32Array(p, &rd->src_id, 1);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, rd->sink_id);
    if (st == STATUS_OK) st = AParcel_writeBool(p, false); /* isExclusive */
    if (st == STATUS_OK) st = end_parcelable(p, &s);
    return st;
}

static binder_status_t write_port_cfg(AParcel* p, const AudioPortCfgState* c) {
    ParcelScope s;
    binder_status_t st = begin_parcelable(p, &s);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, c->id);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, c->port_id);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1);
    if (st == STATUS_OK) st = write_wrapped_int32(p, c->sample_rate > 0 ? c->sample_rate : 48000);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, AUDIO_CHANNEL_LAYOUT_TAG_MASK);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, c->channel_mask > 0 ? c->channel_mask : (c->is_output ? AUDIO_CHANNEL_LAYOUT_STEREO : AUDIO_CHANNEL_LAYOUT_MONO));
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1);
    if (st == STATUS_OK) st = write_audio_format(p);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 0); /* gain null */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, c->is_output ? AUDIO_IO_FLAGS_TAG_OUTPUT : AUDIO_IO_FLAGS_TAG_INPUT);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, c->flags_mask);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* ext union non-null */
    if (st == STATUS_OK) {
        if (c->is_device) {
            st = AParcel_writeInt32(p, AUDIO_PORT_EXT_DEVICE);
            if (st == STATUS_OK) st = AParcel_writeInt32(p, 1);
            if (st == STATUS_OK) st = write_audio_port_device_ext(p, c->device_type);
        } else {
            st = AParcel_writeInt32(p, AUDIO_PORT_EXT_MIX);
            if (st == STATUS_OK) st = AParcel_writeInt32(p, 1);
            if (st == STATUS_OK) st = write_audio_port_mix_ext(p, c->mix_handle > 0 ? c->mix_handle : c->port_id, c->is_output ? 1 : 0);
        }
    }
    if (st == STATUS_OK) st = end_parcelable(p, &s);
    return st;
}

static binder_status_t write_port_cfg_elem(AParcel* p, const void* arrayData, size_t index) {
    const AudioPortCfgState* arr = (const AudioPortCfgState*)arrayData;
    binder_status_t st = AParcel_writeInt32(p, 1);
    if (st == STATUS_OK) st = write_port_cfg(p, &arr[index]);
    return st;
}

static binder_status_t write_audio_patch(AParcel* p, const AudioPatchState* ps) {
    ParcelScope s;
    binder_status_t st = begin_parcelable(p, &s);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, ps->id);
    if (st == STATUS_OK) st = AParcel_writeInt32Array(p, ps->src_ids, ps->src_count);
    if (st == STATUS_OK) st = AParcel_writeInt32Array(p, ps->sink_ids, ps->sink_count);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, ps->latency_ms);
    if (st == STATUS_OK) st = AParcel_writeInt32Array(p, &ps->latency_ms, ps->sink_count > 0 ? 1 : 0);
    if (st == STATUS_OK) st = end_parcelable(p, &s);
    return st;
}

static binder_status_t write_audio_patch_elem(AParcel* p, const void* arrayData, size_t index) {
    const AudioPatchState* arr = (const AudioPatchState*)arrayData;
    binder_status_t st = AParcel_writeInt32(p, 1);
    if (st == STATUS_OK) st = write_audio_patch(p, &arr[index]);
    return st;
}

/* Parse incoming AudioPortConfig parcelable lightly via end-position advance */
static binder_status_t read_port_cfg(const AParcel* p, AudioPortCfgState* out) {
    int32_t start = AParcel_getDataPosition(p);
    int32_t psize = 0;
    binder_status_t st = AParcel_readInt32(p, &psize);
    if (st != STATUS_OK || psize < 4) return STATUS_BAD_VALUE;
    memset(out, 0, sizeof(*out));
    out->sample_rate = 48000;
    out->is_output = true;
    out->channel_mask = AUDIO_CHANNEL_LAYOUT_STEREO;

    if (AParcel_getDataPosition(p) - start < psize) st = AParcel_readInt32(p, &out->id);
    if (st == STATUS_OK && AParcel_getDataPosition(p) - start < psize) st = AParcel_readInt32(p, &out->port_id);

    const PortDef* pd = NULL;
    for (size_t i = 0; i < NUM_PORTS; i++) {
        if (g_ports[i].id == out->port_id) { pd = &g_ports[i]; break; }
    }
    if (pd) {
        out->is_output = pd->is_output;
        out->is_device = pd->is_device;
        out->device_type = pd->dev_type;
        out->mix_handle = pd->mix_handle;
        out->flags_mask = pd->flags_mask;
        out->channel_mask = pd->channel_mask;
        out->sample_rate = pd->sample_rate;
    } else if (out->port_id == 0) {
        out->is_output = true;
        out->port_id = PORT_PRIMARY_OUT_ID;
        out->mix_handle = PORT_PRIMARY_OUT_ID;
        out->flags_mask = AUDIO_OUTPUT_FLAG_PRIMARY;
    }
    AParcel_setDataPosition(p, start + psize);
    return STATUS_OK;
}

static bool int32_arr_alloc(void* arrayData, int32_t length, int32_t** outBuf) {
    int32_t* storage = (int32_t*)arrayData; /* [0] = count, [1..8] = elements */
    if (length <= 0) {
        storage[0] = 0;
        *outBuf = NULL;
        return true;
    }
    if (length > 8) return false;
    storage[0] = length;
    *outBuf = &storage[1];
    return true;
}

static binder_status_t read_audio_patch(const AParcel* p, AudioPatchState* out) {
    int32_t start = AParcel_getDataPosition(p);
    int32_t psize = 0;
    binder_status_t st = AParcel_readInt32(p, &psize);
    if (st != STATUS_OK || psize < 4) return STATUS_BAD_VALUE;
    memset(out, 0, sizeof(*out));
    int32_t tmp_src[9] = {0}, tmp_sink[9] = {0};
    if (AParcel_getDataPosition(p) - start < psize) st = AParcel_readInt32(p, &out->id);
    if (st == STATUS_OK && AParcel_getDataPosition(p) - start < psize) {
        st = AParcel_readInt32Array(p, tmp_src, int32_arr_alloc);
        out->src_count = tmp_src[0];
        if (out->src_count > 0) memcpy(out->src_ids, &tmp_src[1], (size_t)out->src_count * sizeof(int32_t));
    }
    if (st == STATUS_OK && AParcel_getDataPosition(p) - start < psize) {
        st = AParcel_readInt32Array(p, tmp_sink, int32_arr_alloc);
        out->sink_count = tmp_sink[0];
        if (out->sink_count > 0) memcpy(out->sink_ids, &tmp_sink[1], (size_t)out->sink_count * sizeof(int32_t));
    }
    out->latency_ms = 20;
    AParcel_setDataPosition(p, start + psize);
    return STATUS_OK;
}

/* ---------------- FMQ & Stream Worker ---------------- */

typedef struct __attribute__((packed)) {
    uint8_t tag;
    uint8_t pad[3];
    int32_t val; /* int32 fmqByteCount (tag 0) or byte DrainMode (tag 4) */
} FmqCommand;

typedef struct __attribute__((packed)) {
    int64_t frames;
    int64_t timeNs;
} FmqPosition;

typedef struct __attribute__((packed)) {
    int32_t status;
    int32_t fmqByteCount;
    FmqPosition observable;
    FmqPosition hardware;
    int32_t latencyMs;
    int32_t xrunFrames;
    int32_t state;
    int32_t pad;
} FmqReply;

_Static_assert(sizeof(FmqCommand) == 8, "Command size must be 8");
_Static_assert(sizeof(FmqReply) == 56, "Reply size must be 56");

typedef struct {
    int32_t fdIndex;
    int32_t offset;
    int64_t extent;
} FmqGrantor;

/* Layout inside single memfd per queue:
 *   0..7:   readPtr  (uint64)
 *   8..15:  writePtr (uint64)
 *   16..19: evFlag   (uint32 atomic)
 *   64..:   ring buffer
 */
#define MQ_OFF_READPTR  0
#define MQ_OFF_WRITEPTR 8
#define MQ_OFF_EVFLAG   16
#define MQ_OFF_DATA     64

typedef struct {
    int fd;
    uint8_t* map;
    size_t map_size;
    size_t ring_bytes;
    int32_t quantum;
    volatile uint64_t* read_ptr;
    volatile uint64_t* write_ptr;
    _Atomic uint32_t* ev_flag;
    uint8_t* ring;
} SharedMQ;

static int create_shared_mq(SharedMQ* mq, int32_t quantum, size_t ring_bytes, const char* name) {
    memset(mq, 0, sizeof(*mq));
    mq->fd = -1;
    mq->quantum = quantum;
    mq->ring_bytes = ring_bytes;
    mq->map_size = (MQ_OFF_DATA + ring_bytes + 4095U) & ~4095U;
    int fd = (int)syscall(SYS_memfd_create, name, 0 /*MFD_CLOEXEC off for dup*/);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)mq->map_size) != 0) {
        close(fd);
        return -1;
    }
    void* p = mmap(NULL, mq->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        close(fd);
        return -1;
    }
    memset(p, 0, mq->map_size);
    mq->fd = fd;
    mq->map = (uint8_t*)p;
    mq->read_ptr = (volatile uint64_t*)(mq->map + MQ_OFF_READPTR);
    mq->write_ptr = (volatile uint64_t*)(mq->map + MQ_OFF_WRITEPTR);
    mq->ev_flag = (_Atomic uint32_t*)(mq->map + MQ_OFF_EVFLAG);
    mq->ring = mq->map + MQ_OFF_DATA;
    return 0;
}

static void destroy_shared_mq(SharedMQ* mq) {
    if (mq->map) { munmap(mq->map, mq->map_size); mq->map = NULL; }
    if (mq->fd >= 0) { close(mq->fd); mq->fd = -1; }
}

static inline void mq_wake(_Atomic uint32_t* ev, uint32_t bits) {
    atomic_fetch_or_explicit(ev, bits, memory_order_release);
    syscall(SYS_futex, (uint32_t*)ev, FUTEX_WAKE, INT32_MAX, NULL, NULL, 0);
}

static inline void mq_wait_clear(_Atomic uint32_t* ev, uint32_t bit, _Atomic bool* stop) {
    while (!atomic_load_explicit(stop, memory_order_acquire)) {
        uint32_t cur = atomic_load_explicit(ev, memory_order_acquire);
        if (cur & bit) {
            atomic_fetch_and_explicit(ev, ~bit, memory_order_acq_rel);
            return;
        }
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 200000000L }; /* 200ms */
        syscall(SYS_futex, (uint32_t*)ev, FUTEX_WAIT, cur, &ts, NULL, 0);
    }
}

typedef struct {
    _Atomic int refcnt;
    bool is_output;
    SharedMQ cmd_mq;
    SharedMQ reply_mq;
    SharedMQ data_mq;
    _Atomic bool stop;
    pthread_t thread;
    bool thread_started;
    AIBinder* common_binder;
} AudioStreamCtx;

static int64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void* stream_worker_loop(void* arg) {
    AudioStreamCtx* ctx = (AudioStreamCtx*)arg;
    int32_t state = STREAM_STATE_STANDBY;
    int64_t total_frames = 0;
    int64_t next_deadline_ns = 0;

    while (!atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
        uint64_t r = __atomic_load_n(ctx->cmd_mq.read_ptr, __ATOMIC_ACQUIRE);
        uint64_t w = __atomic_load_n(ctx->cmd_mq.write_ptr, __ATOMIC_ACQUIRE);
        if (w - r < sizeof(FmqCommand)) {
            mq_wait_clear(ctx->cmd_mq.ev_flag, FMQ_NOT_EMPTY, &ctx->stop);
            continue;
        }

        size_t off = (size_t)(r % ctx->cmd_mq.ring_bytes);
        FmqCommand cmd;
        if (off + sizeof(FmqCommand) <= ctx->cmd_mq.ring_bytes) {
            memcpy(&cmd, ctx->cmd_mq.ring + off, sizeof(cmd));
        } else {
            size_t first = ctx->cmd_mq.ring_bytes - off;
            memcpy(&cmd, ctx->cmd_mq.ring + off, first);
            memcpy(((uint8_t*)&cmd) + first, ctx->cmd_mq.ring, sizeof(cmd) - first);
        }
        __atomic_store_n(ctx->cmd_mq.read_ptr, r + sizeof(FmqCommand), __ATOMIC_RELEASE);
        mq_wake(ctx->cmd_mq.ev_flag, FMQ_NOT_FULL);

        int32_t fmq_bytes = 0;
        int32_t frame_bytes = ctx->is_output ? 4 : 2;
        switch (cmd.tag) {
            case CMD_TAG_BURST:
                if (cmd.val > 0) {
                    if (ctx->is_output) {
                        uint64_t dr = __atomic_load_n(ctx->data_mq.read_ptr, __ATOMIC_ACQUIRE);
                        uint64_t dw = __atomic_load_n(ctx->data_mq.write_ptr, __ATOMIC_ACQUIRE);
                        uint64_t avail = dw - dr;
                        uint64_t take = ((uint64_t)cmd.val < avail) ? (uint64_t)cmd.val : avail;
                        if (take > 0) {
                            __atomic_store_n(ctx->data_mq.read_ptr, dr + take, __ATOMIC_RELEASE);
                            mq_wake(ctx->data_mq.ev_flag, FMQ_NOT_FULL);
                        }
                        fmq_bytes = (int32_t)take;
                    } else {
                        uint64_t dr = __atomic_load_n(ctx->data_mq.read_ptr, __ATOMIC_ACQUIRE);
                        uint64_t dw = __atomic_load_n(ctx->data_mq.write_ptr, __ATOMIC_ACQUIRE);
                        uint64_t space = ctx->data_mq.ring_bytes - (dw - dr);
                        uint64_t put = ((uint64_t)cmd.val < space) ? (uint64_t)cmd.val : space;
                        if (put > 0) {
                            size_t doff = (size_t)(dw % ctx->data_mq.ring_bytes);
                            if (doff + put <= ctx->data_mq.ring_bytes) {
                                memset(ctx->data_mq.ring + doff, 0, (size_t)put);
                            } else {
                                size_t f = ctx->data_mq.ring_bytes - doff;
                                memset(ctx->data_mq.ring + doff, 0, f);
                                memset(ctx->data_mq.ring, 0, (size_t)put - f);
                            }
                            __atomic_store_n(ctx->data_mq.write_ptr, dw + put, __ATOMIC_RELEASE);
                            mq_wake(ctx->data_mq.ev_flag, FMQ_NOT_EMPTY);
                        }
                        fmq_bytes = (int32_t)put;
                    }
                    int64_t burst_frames = fmq_bytes / frame_bytes;
                    total_frames += burst_frames;
                    state = STREAM_STATE_ACTIVE;

                    /* Pace burst consumption at real-time 48 kHz so AudioFlinger never busy-spins */
                    int64_t period_ns = (burst_frames > 0)
                        ? (burst_frames * 1000000000LL) / 48000LL
                        : 20000000LL; /* 20 ms default if burst was empty */
                    if (period_ns < 5000000LL) period_ns = 5000000LL;
                    int64_t now_ns = monotonic_ns();
                    if (next_deadline_ns == 0 || now_ns - next_deadline_ns > 100000000LL) {
                        next_deadline_ns = now_ns + period_ns;
                    } else {
                        next_deadline_ns += period_ns;
                    }
                    if (!atomic_load_explicit(&ctx->stop, memory_order_acquire) && next_deadline_ns > now_ns) {
                        struct timespec req = {
                            .tv_sec = (time_t)(next_deadline_ns / 1000000000LL),
                            .tv_nsec = (long)(next_deadline_ns % 1000000000LL),
                        };
                        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &req, NULL) == EINTR &&
                               !atomic_load_explicit(&ctx->stop, memory_order_acquire)) {
                        }
                    }
                }
                break;
            case CMD_TAG_START:
                next_deadline_ns = 0;
                state = (state == STREAM_STATE_PAUSED) ? STREAM_STATE_ACTIVE : STREAM_STATE_IDLE;
                break;
            case CMD_TAG_HAL_RESERVED_EXIT:
                break;
            case CMD_TAG_DRAIN:
            case CMD_TAG_FLUSH:
                next_deadline_ns = 0;
                state = STREAM_STATE_IDLE;
                break;
            case CMD_TAG_STANDBY:
                next_deadline_ns = 0;
                state = STREAM_STATE_STANDBY;
                break;
            case CMD_TAG_PAUSE:
                next_deadline_ns = 0;
                state = STREAM_STATE_PAUSED;
                break;
            case CMD_TAG_GET_STATUS:
            default:
                break;
        }

        FmqReply rep;
        memset(&rep, 0, sizeof(rep));
        rep.status = 0; /* OK */
        rep.fmqByteCount = fmq_bytes;
        rep.observable.frames = total_frames;
        rep.observable.timeNs = monotonic_ns();
        rep.hardware = rep.observable;
        rep.latencyMs = 20;
        rep.xrunFrames = 0;
        rep.state = state;

        uint64_t rr = __atomic_load_n(ctx->reply_mq.read_ptr, __ATOMIC_ACQUIRE);
        uint64_t rw = __atomic_load_n(ctx->reply_mq.write_ptr, __ATOMIC_ACQUIRE);
        if (ctx->reply_mq.ring_bytes - (rw - rr) >= sizeof(FmqReply)) {
            size_t roff = (size_t)(rw % ctx->reply_mq.ring_bytes);
            if (roff + sizeof(FmqReply) <= ctx->reply_mq.ring_bytes) {
                memcpy(ctx->reply_mq.ring + roff, &rep, sizeof(rep));
            } else {
                size_t f = ctx->reply_mq.ring_bytes - roff;
                memcpy(ctx->reply_mq.ring + roff, &rep, f);
                memcpy(ctx->reply_mq.ring, ((const uint8_t*)&rep) + f, sizeof(rep) - f);
            }
            __atomic_store_n(ctx->reply_mq.write_ptr, rw + sizeof(FmqReply), __ATOMIC_RELEASE);
            mq_wake(ctx->reply_mq.ev_flag, FMQ_NOT_EMPTY);
        }
    }
    return NULL;
}

/* ---------------- Parceling MQDescriptor & StreamDescriptor ---------------- */

static binder_status_t write_grantor_elem(AParcel* p, const void* arrayData, size_t index) {
    const FmqGrantor* g = &((const FmqGrantor*)arrayData)[index];
    binder_status_t st = AParcel_writeInt32(p, 1);
    if (st != STATUS_OK) return st;
    ParcelScope s;
    st = begin_parcelable(p, &s);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, g->fdIndex);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, g->offset);
    if (st == STATUS_OK) st = AParcel_writeInt64(p, g->extent);
    if (st == STATUS_OK) st = end_parcelable(p, &s);
    return st;
}

static binder_status_t write_pfd_elem(AParcel* p, const void* arrayData, size_t index) {
    const int* fds = (const int*)arrayData;
    return AParcel_writeParcelFileDescriptor(p, fds[index]);
}

static binder_status_t write_mq_descriptor(AParcel* p, const SharedMQ* mq) {
    FmqGrantor grantors[4] = {
        { 0, MQ_OFF_READPTR,  8 },
        { 0, MQ_OFF_WRITEPTR, 8 },
        { 0, MQ_OFF_DATA,     (int64_t)mq->ring_bytes },
        { 0, MQ_OFF_EVFLAG,   4 },
    };
    ParcelScope s_mq, s_nh;
    binder_status_t st = begin_parcelable(p, &s_mq);
    if (st == STATUS_OK) st = AParcel_writeParcelableArray(p, grantors, 4, write_grantor_elem);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* handle non-null */
    if (st == STATUS_OK) {
        st = begin_parcelable(p, &s_nh);
        if (st == STATUS_OK) st = AParcel_writeParcelableArray(p, &mq->fd, 1, write_pfd_elem);
        if (st == STATUS_OK) st = AParcel_writeInt32Array(p, NULL, 0); /* ints */
        if (st == STATUS_OK) st = end_parcelable(p, &s_nh);
    }
    if (st == STATUS_OK) st = AParcel_writeInt32(p, mq->quantum);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 0); /* flags */
    if (st == STATUS_OK) st = end_parcelable(p, &s_mq);
    return st;
}

static binder_status_t write_stream_descriptor(AParcel* p, const AudioStreamCtx* ctx, int64_t buf_frames) {
    ParcelScope s_sd;
    binder_status_t st = begin_parcelable(p, &s_sd);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1);
    if (st == STATUS_OK) st = write_mq_descriptor(p, &ctx->cmd_mq);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1);
    if (st == STATUS_OK) st = write_mq_descriptor(p, &ctx->reply_mq);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, ctx->is_output ? 4 : 2); /* frameSizeBytes */
    if (st == STATUS_OK) st = AParcel_writeInt64(p, buf_frames);
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* audio AudioBuffer union non-null */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 0); /* tag: fmq */
    if (st == STATUS_OK) st = AParcel_writeInt32(p, 1); /* fmq non-null */
    if (st == STATUS_OK) st = write_mq_descriptor(p, &ctx->data_mq);
    if (st == STATUS_OK) st = end_parcelable(p, &s_sd);
    return st;
}

/* ---------------- Binder classes ---------------- */

static const AIBinder_Class* g_cls_config = NULL;
static const AIBinder_Class* g_cls_module = NULL;
static const AIBinder_Class* g_cls_stream_out = NULL;
static const AIBinder_Class* g_cls_stream_in = NULL;
static const AIBinder_Class* g_cls_stream_common = NULL;
static const AIBinder_Class* g_cls_effect_factory = NULL;

static void* noop_onCreate(void* args) { return args; }
static void noop_onDestroy(void* userData) { (void)userData; }

static binder_status_t handle_meta_tx(transaction_code_t code, AParcel* out, int32_t ver, const char* hash) {
    if (code == TX_GET_INTERFACE_VERSION) {
        AStatus* st = AStatus_newOk();
        AParcel_writeStatusHeader(out, st);
        AStatus_delete(st);
        return AParcel_writeInt32(out, ver);
    }
    if (code == TX_GET_INTERFACE_HASH) {
        AStatus* st = AStatus_newOk();
        AParcel_writeStatusHeader(out, st);
        AStatus_delete(st);
        return write_cstr(out, hash);
    }
    return STATUS_UNKNOWN_TRANSACTION;
}

static binder_status_t reply_ok_empty(AParcel* out) {
    AStatus* st = AStatus_newOk();
    binder_status_t bs = AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
    return bs;
}

static binder_status_t reply_unsupported(AParcel* out) {
    AStatus* st = AStatus_fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    binder_status_t bs = AParcel_writeStatusHeader(out, st);
    AStatus_delete(st);
    return bs;
}

static void ctx_release(AudioStreamCtx* ctx) {
    if (!ctx) return;
    if (atomic_fetch_sub_explicit(&ctx->refcnt, 1, memory_order_acq_rel) == 1) {
        atomic_store_explicit(&ctx->stop, true, memory_order_release);
        if (ctx->cmd_mq.ev_flag) mq_wake(ctx->cmd_mq.ev_flag, FMQ_NOT_EMPTY);
        if (ctx->thread_started) {
            pthread_join(ctx->thread, NULL);
            ctx->thread_started = false;
        }
        destroy_shared_mq(&ctx->cmd_mq);
        destroy_shared_mq(&ctx->reply_mq);
        destroy_shared_mq(&ctx->data_mq);
        free(ctx);
    }
}

/* IStreamCommon */
static void stream_common_onDestroy(void* userData) {
    ctx_release((AudioStreamCtx*)userData);
}

static binder_status_t stream_common_onTransact(
        AIBinder* binder, transaction_code_t code, const AParcel* in, AParcel* out) {
    (void)in;
    AudioStreamCtx* ctx = (AudioStreamCtx*)AIBinder_getUserData(binder);
    if (code == TX_GET_INTERFACE_VERSION || code == TX_GET_INTERFACE_HASH) {
        return handle_meta_tx(code, out, CORE_IFACE_VERSION, CORE_IFACE_HASH);
    }
    switch (code) {
        case 1: /* close */
            if (ctx) {
                atomic_store_explicit(&ctx->stop, true, memory_order_release);
                if (ctx->cmd_mq.ev_flag) mq_wake(ctx->cmd_mq.ev_flag, FMQ_NOT_EMPTY);
                if (ctx->thread_started) {
                    pthread_join(ctx->thread, NULL);
                    ctx->thread_started = false;
                }
            }
            return reply_ok_empty(out);
        case 2: /* prepareToClose */
        case 3: /* updateHwAvSyncId */
        case 5: /* setVendorParameters */
        case 6: /* addEffect */
        case 7: /* removeEffect */
            return reply_ok_empty(out);
        case 4: /* getVendorParameters */
            reply_ok_empty(out);
            return AParcel_writeParcelableArray(out, NULL, 0, write_empty_elem);
        case 8: /* createMmapBuffer */
            return reply_unsupported(out);
        default:
            return reply_unsupported(out);
    }
}

/* IStreamOut & IStreamIn */
static void stream_ctx_onDestroy(void* userData) {
    AudioStreamCtx* ctx = (AudioStreamCtx*)userData;
    if (!ctx) return;
    if (ctx->common_binder) {
        AIBinder* cb = ctx->common_binder;
        ctx->common_binder = NULL;
        AIBinder_decStrong(cb); /* common_onDestroy will release common's ref if no remote refs remain */
    }
    ctx_release(ctx);
}

static binder_status_t stream_out_onTransact(
        AIBinder* binder, transaction_code_t code, const AParcel* in, AParcel* out) {
    (void)in;
    AudioStreamCtx* ctx = (AudioStreamCtx*)AIBinder_getUserData(binder);
    if (code == TX_GET_INTERFACE_VERSION || code == TX_GET_INTERFACE_HASH) {
        return handle_meta_tx(code, out, CORE_IFACE_VERSION, CORE_IFACE_HASH);
    }
    switch (code) {
        case 1: /* getStreamCommon */
            reply_ok_empty(out);
            return AParcel_writeStrongBinder(out, ctx ? ctx->common_binder : NULL);
        case 2: /* updateMetadata */
        case 3: /* updateOffloadMetadata */
        case 5: /* setHwVolume */
        case 7: /* setAudioDescriptionMixLevel */
        case 9: /* setDualMonoMode */
        case 11: /* setLatencyMode */
        case 13: /* setPlaybackRateParameters */
        case 14: /* selectPresentation */
            return reply_ok_empty(out);
        case 4: /* getHwVolume */
            reply_ok_empty(out);
            return AParcel_writeFloatArray(out, NULL, 0);
        case 6: /* getAudioDescriptionMixLevel */
            reply_ok_empty(out);
            return AParcel_writeFloat(out, 0.0f);
        case 8: /* getDualMonoMode */
            reply_ok_empty(out);
            return AParcel_writeInt32(out, 0);
        case 10: /* getRecommendedLatencyModes */
            reply_ok_empty(out);
            return AParcel_writeInt32Array(out, NULL, 0);
        default:
            return reply_unsupported(out);
    }
}

static binder_status_t stream_in_onTransact(
        AIBinder* binder, transaction_code_t code, const AParcel* in, AParcel* out) {
    (void)in;
    AudioStreamCtx* ctx = (AudioStreamCtx*)AIBinder_getUserData(binder);
    if (code == TX_GET_INTERFACE_VERSION || code == TX_GET_INTERFACE_HASH) {
        return handle_meta_tx(code, out, CORE_IFACE_VERSION, CORE_IFACE_HASH);
    }
    switch (code) {
        case 1: /* getStreamCommon */
            reply_ok_empty(out);
            return AParcel_writeStrongBinder(out, ctx ? ctx->common_binder : NULL);
        case 2: /* getActiveMicrophones */
            reply_ok_empty(out);
            return AParcel_writeParcelableArray(out, NULL, 0, write_empty_elem);
        case 4: /* getHwGain */
            reply_ok_empty(out);
            return AParcel_writeFloatArray(out, NULL, 0);
        case 3: /* getMicrophoneDirection */
        case 6: /* getMicrophoneFieldDimension */
            return reply_unsupported(out);
        case 5: /* setHwGain */
        case 7: /* setMicrophoneFieldDimension */
        case 8: /* setMicrophoneDirection */
        case 9: /* updateMetadata */
            return reply_ok_empty(out);
        default:
            return reply_unsupported(out);
    }
}

/* IConfig */
static binder_status_t config_onTransact(
        AIBinder* binder, transaction_code_t code, const AParcel* in, AParcel* out) {
    (void)binder; (void)in;
    if (code == TX_GET_INTERFACE_VERSION || code == TX_GET_INTERFACE_HASH) {
        return handle_meta_tx(code, out, CORE_IFACE_VERSION, CORE_IFACE_HASH);
    }
    if (code == 1) { /* getSurroundSoundConfig */
        reply_ok_empty(out);
        binder_status_t st = AParcel_writeInt32(out, 1);
        ParcelScope s;
        if (st == STATUS_OK) st = begin_parcelable(out, &s);
        if (st == STATUS_OK) st = AParcel_writeParcelableArray(out, NULL, 0, write_empty_elem);
        if (st == STATUS_OK) st = end_parcelable(out, &s);
        return st;
    }
    if (code == 2) { /* getEngineConfig -> trigger fallback to /vendor/etc/audio_policy_configuration.xml */
        return reply_unsupported(out);
    }
    return STATUS_UNKNOWN_TRANSACTION;
}

/* Helper to open output/input stream */
static AudioStreamCtx* spawn_stream(bool is_output, int64_t buf_frames, AIBinder** out_stream_binder) {
    AudioStreamCtx* ctx = (AudioStreamCtx*)calloc(1, sizeof(AudioStreamCtx));
    if (!ctx) return NULL;
    atomic_init(&ctx->refcnt, 2);
    ctx->is_output = is_output;
    if (buf_frames < 960) buf_frames = 960; /* 20 ms @ 48 kHz, multiple of 16 */
    size_t data_bytes = (size_t)buf_frames * (is_output ? 4U : 2U);
    if (data_bytes < 4096) data_bytes = 4096;

    if (create_shared_mq(&ctx->cmd_mq, (int32_t)sizeof(FmqCommand), 8 * sizeof(FmqCommand), "a9_cmd_mq") != 0 ||
        create_shared_mq(&ctx->reply_mq, (int32_t)sizeof(FmqReply), 8 * sizeof(FmqReply), "a9_rep_mq") != 0 ||
        create_shared_mq(&ctx->data_mq, 1, data_bytes, "a9_data_mq") != 0) {
        atomic_store_explicit(&ctx->refcnt, 1, memory_order_release);
        ctx_release(ctx);
        return NULL;
    }

    ctx->common_binder = AIBinder_new(g_cls_stream_common, ctx);
    AIBinder_markVintfStability(ctx->common_binder);
    AIBinder* sb = AIBinder_new(is_output ? g_cls_stream_out : g_cls_stream_in, ctx);
    AIBinder_markVintfStability(sb);
    *out_stream_binder = sb;

    if (pthread_create(&ctx->thread, NULL, stream_worker_loop, ctx) == 0) {
        ctx->thread_started = true;
    }
    ALOGI("Opened %s stream (frames=%lld dataBytes=%zu)", is_output ? "output" : "input",
          (long long)buf_frames, data_bytes);
    return ctx;
}

static int64_t parse_stream_args_buf_frames(const AParcel* in, bool is_out) {
    int32_t marker = 0, psize = 0, port_cfg_id = 0;
    int64_t buf_frames = 1024;
    if (AParcel_readInt32(in, &marker) != STATUS_OK || !marker) return buf_frames;
    int32_t start = AParcel_getDataPosition(in);
    if (AParcel_readInt32(in, &psize) != STATUS_OK || psize < 4) return buf_frames;
    AParcel_readInt32(in, &port_cfg_id);
    /* SourceMetadata / SinkMetadata parcelable */
    int32_t m1 = 0;
    if (AParcel_readInt32(in, &m1) == STATUS_OK && m1) {
        int32_t s1 = AParcel_getDataPosition(in), sz1 = 0;
        if (AParcel_readInt32(in, &sz1) == STATUS_OK && sz1 >= 4) AParcel_setDataPosition(in, s1 + sz1);
    }
    if (is_out) {
        /* nullable AudioOffloadInfo */
        int32_t m2 = 0;
        if (AParcel_readInt32(in, &m2) == STATUS_OK && m2) {
            int32_t s2 = AParcel_getDataPosition(in), sz2 = 0;
            if (AParcel_readInt32(in, &sz2) == STATUS_OK && sz2 >= 4) AParcel_setDataPosition(in, s2 + sz2);
        }
    }
    if (AParcel_getDataPosition(in) - start < psize) {
        int64_t val = 0;
        if (AParcel_readInt64(in, &val) == STATUS_OK && val > 0 && val <= 65536) buf_frames = val;
    }
    return buf_frames;
}

/* IModule */
static binder_status_t module_onTransact(
        AIBinder* binder, transaction_code_t code, const AParcel* in, AParcel* out) {
    (void)binder;
    if (code == TX_GET_INTERFACE_VERSION || code == TX_GET_INTERFACE_HASH) {
        return handle_meta_tx(code, out, CORE_IFACE_VERSION, CORE_IFACE_HASH);
    }

    switch (code) {
        case 1:  /* setModuleDebug */
        case 7:  /* disconnectExternalDevice */
        case 19: /* resetAudioPatch */
        case 20: /* resetAudioPortConfig */
        case 22: /* setMasterMute */
        case 24: /* setMasterVolume */
        case 26: /* setMicMute */
        case 28: /* updateAudioMode */
        case 29: /* updateScreenRotation */
        case 30: /* updateScreenState */
        case 34: /* setVendorParameters */
        case 35: /* addDeviceEffect */
        case 36: /* removeDeviceEffect */
        case 39: /* setAggregateSinkDelay */
        case 40: /* setAggregateSourceDelay */
        case 41: /* setPrepareToPowerDown */
            return reply_ok_empty(out);

        case 2: /* getTelephony */
        case 3: /* getBluetooth */
        case 4: /* getBluetoothA2dp */
        case 5: /* getBluetoothLe */
        case 31: /* getSoundDose */
            reply_ok_empty(out);
            return AParcel_writeStrongBinder(out, NULL);

        case 6: /* connectExternalDevice */
            return reply_unsupported(out);

        case 8: /* getAudioPatches */
            pthread_mutex_lock(&g_state_lock);
            reply_ok_empty(out);
            binder_status_t bp = AParcel_writeParcelableArray(out, g_patches, g_num_patches, write_audio_patch_elem);
            pthread_mutex_unlock(&g_state_lock);
            return bp;

        case 9: { /* getAudioPort(portId) */
            int32_t pid = 0;
            AParcel_readInt32(in, &pid);
            const PortDef* pd = NULL;
            for (size_t i = 0; i < NUM_PORTS; i++) {
                if (g_ports[i].id == pid) { pd = &g_ports[i]; break; }
            }
            if (!pd) return reply_unsupported(out);
            reply_ok_empty(out);
            binder_status_t st = AParcel_writeInt32(out, 1);
            if (st == STATUS_OK) st = write_audio_port(out, pd);
            return st;
        }

        case 10: /* getAudioPortConfigs */
            pthread_mutex_lock(&g_state_lock);
            reply_ok_empty(out);
            binder_status_t bc = AParcel_writeParcelableArray(out, g_cfgs, g_num_cfgs, write_port_cfg_elem);
            pthread_mutex_unlock(&g_state_lock);
            return bc;

        case 11: /* getAudioPorts */
            ALOGI("getAudioPorts (%zu ports)", NUM_PORTS);
            reply_ok_empty(out);
            return AParcel_writeParcelableArray(out, g_ports, NUM_PORTS, write_audio_port_elem);

        case 12: /* getAudioRoutes */
            ALOGI("getAudioRoutes (%zu routes)", NUM_ROUTES);
            reply_ok_empty(out);
            return AParcel_writeParcelableArray(out, g_routes, NUM_ROUTES, write_route_elem);

        case 13: { /* getAudioRoutesForAudioPort(portId) */
            int32_t pid = 0;
            AParcel_readInt32(in, &pid);
            RouteDef matched[NUM_ROUTES];
            int32_t n = 0;
            for (size_t i = 0; i < NUM_ROUTES; i++) {
                if (g_routes[i].src_id == pid || g_routes[i].sink_id == pid) matched[n++] = g_routes[i];
            }
            reply_ok_empty(out);
            return AParcel_writeParcelableArray(out, matched, n, write_route_elem);
        }

        case 14: /* openInputStream */
        case 15: { /* openOutputStream */
            bool is_out = (code == 15);
            int64_t buf_frames = parse_stream_args_buf_frames(in, is_out);
            int64_t raw_frames = buf_frames;
            if (buf_frames < 960) buf_frames = 960; /* 20 ms @ 48 kHz, multiple of 16 */
            ALOGI("openStream request is_out=%d raw_frames=%lld clamped_frames=%lld",
                  is_out ? 1 : 0, (long long)raw_frames, (long long)buf_frames);
            AIBinder* stream_binder = NULL;
            AudioStreamCtx* ctx = spawn_stream(is_out, buf_frames, &stream_binder);
            if (!ctx || !stream_binder) return reply_unsupported(out);
            reply_ok_empty(out);
            binder_status_t st = AParcel_writeInt32(out, 1); /* Return parcelable non-null */
            ParcelScope s_ret;
            if (st == STATUS_OK) st = begin_parcelable(out, &s_ret);
            if (st == STATUS_OK) st = AParcel_writeStrongBinder(out, stream_binder);
            if (st == STATUS_OK) st = AParcel_writeInt32(out, 1); /* StreamDescriptor non-null */
            if (st == STATUS_OK) st = write_stream_descriptor(out, ctx, buf_frames);
            if (st == STATUS_OK) st = end_parcelable(out, &s_ret);
            AIBinder_decStrong(stream_binder);
            return st;
        }

        case 16: { /* getSupportedPlaybackRateFactors */
            reply_ok_empty(out);
            binder_status_t st = AParcel_writeInt32(out, 1);
            ParcelScope s;
            if (st == STATUS_OK) st = begin_parcelable(out, &s);
            if (st == STATUS_OK) st = AParcel_writeFloat(out, 0.5f);
            if (st == STATUS_OK) st = AParcel_writeFloat(out, 2.0f);
            if (st == STATUS_OK) st = AParcel_writeFloat(out, 0.5f);
            if (st == STATUS_OK) st = AParcel_writeFloat(out, 2.0f);
            if (st == STATUS_OK) st = end_parcelable(out, &s);
            return st;
        }

        case 17: { /* setAudioPatch */
            int32_t marker = 0;
            AudioPatchState req;
            memset(&req, 0, sizeof(req));
            AParcel_readInt32(in, &marker);
            if (marker) read_audio_patch(in, &req);
            pthread_mutex_lock(&g_state_lock);
            if (req.id == 0) req.id = g_next_patch_id++;
            bool found = false;
            for (int32_t i = 0; i < g_num_patches; i++) {
                if (g_patches[i].id == req.id) { g_patches[i] = req; found = true; break; }
            }
            if (!found && g_num_patches < MAX_PATCHES) g_patches[g_num_patches++] = req;
            pthread_mutex_unlock(&g_state_lock);
            reply_ok_empty(out);
            binder_status_t st = AParcel_writeInt32(out, 1);
            if (st == STATUS_OK) st = write_audio_patch(out, &req);
            return st;
        }

        case 18: { /* setAudioPortConfig -> return bool first, then out AudioPortConfig suggested! */
            int32_t marker = 0;
            AudioPortCfgState req;
            memset(&req, 0, sizeof(req));
            AParcel_readInt32(in, &marker);
            if (marker) read_port_cfg(in, &req);
            pthread_mutex_lock(&g_state_lock);
            if (req.id == 0) req.id = g_next_config_id++;
            bool found = false;
            for (int32_t i = 0; i < g_num_cfgs; i++) {
                if (g_cfgs[i].id == req.id) { g_cfgs[i] = req; found = true; break; }
            }
            if (!found && g_num_cfgs < MAX_CFGS) g_cfgs[g_num_cfgs++] = req;
            pthread_mutex_unlock(&g_state_lock);
            ALOGI("setAudioPortConfig id=%d port=%d out=%d dev=%d flags=0x%x",
                  req.id, req.port_id, req.is_output ? 1 : 0, req.is_device ? 1 : 0, req.flags_mask);
            reply_ok_empty(out);
            binder_status_t st = AParcel_writeBool(out, true);
            if (st == STATUS_OK) st = AParcel_writeInt32(out, 1);
            if (st == STATUS_OK) st = write_port_cfg(out, &req);
            return st;
        }

        case 21: /* getMasterMute */
            reply_ok_empty(out);
            return AParcel_writeBool(out, g_master_mute);
        case 23: /* getMasterVolume */
            reply_ok_empty(out);
            return AParcel_writeFloat(out, g_master_volume);
        case 25: /* getMicMute */
            reply_ok_empty(out);
            return AParcel_writeBool(out, g_mic_mute);
        case 27: /* getMicrophones */
            reply_ok_empty(out);
            return AParcel_writeParcelableArray(out, NULL, 0, write_empty_elem);
        case 32: /* generateHwAvSyncId */
            reply_ok_empty(out);
            return AParcel_writeInt32(out, g_next_hw_av_sync++);
        case 33: /* getVendorParameters */
        case 37: /* getMmapPolicyInfos */
            reply_ok_empty(out);
            return AParcel_writeParcelableArray(out, NULL, 0, write_empty_elem);
        case 38: /* supportsVariableLatency */
            reply_ok_empty(out);
            return AParcel_writeBool(out, false);
        default:
            return reply_unsupported(out);
    }
}

/* Effect IFactory */
static binder_status_t effect_factory_onTransact(
        AIBinder* binder, transaction_code_t code, const AParcel* in, AParcel* out) {
    (void)binder; (void)in;
    if (code == TX_GET_INTERFACE_VERSION || code == TX_GET_INTERFACE_HASH) {
        return handle_meta_tx(code, out, EFFECT_IFACE_VERSION, EFFECT_IFACE_HASH);
    }
    switch (code) {
        case 1: /* queryEffects */
        case 4: /* queryProcessing */
            reply_ok_empty(out);
            return AParcel_writeParcelableArray(out, NULL, 0, write_empty_elem);
        case 2: /* createEffect */
            return reply_unsupported(out);
        case 3: /* destroyEffect */
            return reply_ok_empty(out);
        default:
            return reply_unsupported(out);
    }
}

int main(void) {
    ALOGI("Starting a9_audio_aidl_service (core v%d, effect v%d)", CORE_IFACE_VERSION, EFFECT_IFACE_VERSION);
    ABinderProcess_setThreadPoolMaxThreadCount(4);

    g_cls_config = AIBinder_Class_define("android.hardware.audio.core.IConfig", noop_onCreate, noop_onDestroy, config_onTransact);
    g_cls_module = AIBinder_Class_define("android.hardware.audio.core.IModule", noop_onCreate, noop_onDestroy, module_onTransact);
    g_cls_stream_out = AIBinder_Class_define("android.hardware.audio.core.IStreamOut", noop_onCreate, stream_ctx_onDestroy, stream_out_onTransact);
    g_cls_stream_in = AIBinder_Class_define("android.hardware.audio.core.IStreamIn", noop_onCreate, stream_ctx_onDestroy, stream_in_onTransact);
    g_cls_stream_common = AIBinder_Class_define("android.hardware.audio.core.IStreamCommon", noop_onCreate, stream_common_onDestroy, stream_common_onTransact);
    g_cls_effect_factory = AIBinder_Class_define("android.hardware.audio.effect.IFactory", noop_onCreate, noop_onDestroy, effect_factory_onTransact);

    AIBinder* b_cfg = AIBinder_new(g_cls_config, (void*)1);
    AIBinder* b_mod = AIBinder_new(g_cls_module, (void*)1);
    AIBinder* b_eff = AIBinder_new(g_cls_effect_factory, (void*)1);

    AIBinder_markVintfStability(b_cfg);
    AIBinder_markVintfStability(b_mod);
    AIBinder_markVintfStability(b_eff);

    binder_status_t s1 = AServiceManager_addService(b_cfg, "android.hardware.audio.core.IConfig/default");
    binder_status_t s2 = AServiceManager_addService(b_mod, "android.hardware.audio.core.IModule/default");
    binder_status_t s3 = AServiceManager_addService(b_eff, "android.hardware.audio.effect.IFactory/default");
    ALOGI("Registered services: IConfig=%d IModule=%d IFactory=%d", s1, s2, s3);

    ABinderProcess_startThreadPool();
    ABinderProcess_joinThreadPool();
    return 0;
}
