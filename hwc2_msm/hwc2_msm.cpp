#define LOG_TAG "hwcomposer_msm"
#include <log/log.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <condition_variable>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <cutils/native_handle.h>
#include <drm_fourcc.h>
#include <hardware/gralloc.h>
#include <hardware/hardware.h>
#include <hardware/hwcomposer2.h>
#include <system/graphics.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#ifndef DRM_FORMAT_MOD_INVALID
#define DRM_FORMAT_MOD_INVALID ((1ULL << 56) - 1)
#endif

namespace {

enum {
    CROS_GRALLOC_DRM_GET_DIMENSIONS = 2,
    CROS_GRALLOC_DRM_GET_BACKING_STORE = 3,
    CROS_GRALLOC_DRM_GET_BUFFER_INFO = 4,
};

struct cros_gralloc0_buffer_info {
    uint32_t drm_fourcc;
    int num_fds;
    int fds[4];
    uint64_t modifier;
    uint32_t offset[4];
    uint32_t stride[4];
};

static constexpr int32_t kQcomGrallocMagic = 0x676d736d; // 'msmg'
static constexpr int32_t kQcomPrivFlagUbwcAligned = 0x08000000;

static bool QcomHalFormatToDrm(int32_t hal_format, uint32_t *out_fourcc, uint32_t *out_bpp) {
    switch (hal_format) {
        case HAL_PIXEL_FORMAT_RGBA_8888:
            *out_fourcc = DRM_FORMAT_ABGR8888;
            *out_bpp = 4;
            return true;
        case HAL_PIXEL_FORMAT_RGBX_8888:
            *out_fourcc = DRM_FORMAT_XBGR8888;
            *out_bpp = 4;
            return true;
        case HAL_PIXEL_FORMAT_RGB_888:
            *out_fourcc = DRM_FORMAT_BGR888;
            *out_bpp = 3;
            return true;
        case HAL_PIXEL_FORMAT_RGB_565:
            *out_fourcc = DRM_FORMAT_RGB565;
            *out_bpp = 2;
            return true;
        case HAL_PIXEL_FORMAT_BGRA_8888:
            *out_fourcc = DRM_FORMAT_ARGB8888;
            *out_bpp = 4;
            return true;
        default:
            return false;
    }
}

static bool IsQcomPrivateHandle(buffer_handle_t handle, int32_t *out_magic = nullptr) {
    if (!handle) return false;
    if (handle->version != static_cast<int>(sizeof(native_handle_t)) ||
        handle->numFds != 2 || handle->numInts < 22) {
        return false;
    }
    const uint8_t *base = reinterpret_cast<const uint8_t *>(handle);
    int32_t magic = 0;
    memcpy(&magic, base + 0x14, sizeof(magic));
    if (out_magic) *out_magic = magic;
    return magic == kQcomGrallocMagic;
}

static bool TryParseQcomPrivateHandle(buffer_handle_t handle, uint32_t default_w,
                                      uint32_t default_h, uint64_t *out_store,
                                      bool *out_has_store,
                                      cros_gralloc0_buffer_info *out_info,
                                      uint32_t *out_w, uint32_t *out_h) {
    if (!IsQcomPrivateHandle(handle)) return false;

    int fd = handle->data[0];
    if (fd < 0) return false;

    // Verified against /vendor/lib64/hw/gralloc.sdm660.so (QTI gralloc1 private_handle_t):
    //   +0x0c fd, +0x10 fd_metadata, +0x14 magic ('msmg'), +0x18 flags,
    //   +0x1c aligned_w, +0x20 aligned_h, +0x24 unaligned_w, +0x28 unaligned_h,
    //   +0x2c format, +0x58 uint64 id (GetBackingStore).
    const uint8_t *base = reinterpret_cast<const uint8_t *>(handle);
    int32_t flags = 0, aligned_w = 0, aligned_h = 0, unaligned_w = 0, unaligned_h = 0, format = 0;
    uint64_t id = 0;
    memcpy(&flags, base + 0x18, sizeof(flags));
    memcpy(&aligned_w, base + 0x1c, sizeof(aligned_w));
    memcpy(&aligned_h, base + 0x20, sizeof(aligned_h));
    memcpy(&unaligned_w, base + 0x24, sizeof(unaligned_w));
    memcpy(&unaligned_h, base + 0x28, sizeof(unaligned_h));
    memcpy(&format, base + 0x2c, sizeof(format));
    memcpy(&id, base + 0x58, sizeof(id));

    if (flags & kQcomPrivFlagUbwcAligned) return false;

    uint32_t fourcc = 0, bpp = 0;
    if (!QcomHalFormatToDrm(format, &fourcc, &bpp)) return false;
    if (aligned_w <= 0) return false;

    uint32_t w = (unaligned_w > 0) ? static_cast<uint32_t>(unaligned_w)
                                   : static_cast<uint32_t>(aligned_w);
    uint32_t h = (unaligned_h > 0) ? static_cast<uint32_t>(unaligned_h)
                                   : (aligned_h > 0 ? static_cast<uint32_t>(aligned_h) : default_h);
    if (w == 0) w = default_w;

    *out_store = id;
    *out_has_store = (id != 0);
    memset(out_info, 0, sizeof(*out_info));
    out_info->drm_fourcc = fourcc;
    out_info->num_fds = 1;
    out_info->fds[0] = fd;
    out_info->modifier = 0;
    out_info->offset[0] = 0;
    out_info->stride[0] = static_cast<uint32_t>(aligned_w) * bpp;
    *out_w = w;
    *out_h = h;
    return true;
}

static constexpr hwc2_display_t kPrimaryDisplay = 0;
static constexpr hwc2_config_t kDefaultConfig = 0;
static constexpr size_t kMaxFbCacheSize = 32;

struct DrmPropMap {
    std::unordered_map<std::string, uint32_t> ids;
    std::unordered_map<std::string, std::unordered_map<std::string, uint64_t>> enums;

    bool Load(int fd, uint32_t obj_id, uint32_t obj_type,
              std::unordered_map<uint32_t, uint64_t> *cur_vals = nullptr) {
        ids.clear();
        enums.clear();
        drmModeObjectPropertiesPtr props = drmModeObjectGetProperties(fd, obj_id, obj_type);
        if (!props) return false;
        for (uint32_t i = 0; i < props->count_props; ++i) {
            if (cur_vals) (*cur_vals)[props->props[i]] = props->prop_values[i];
            drmModePropertyPtr p = drmModeGetProperty(fd, props->props[i]);
            if (p) {
                ids[p->name] = p->prop_id;
                if (p->flags & (DRM_MODE_PROP_ENUM | DRM_MODE_PROP_BITMASK)) {
                    auto &em = enums[p->name];
                    for (int e = 0; e < p->count_enums; ++e) {
                        uint64_t v = (p->flags & DRM_MODE_PROP_BITMASK)
                                         ? (1ULL << p->enums[e].value)
                                         : p->enums[e].value;
                        em[p->enums[e].name] = v;
                    }
                }
                drmModeFreeProperty(p);
            }
        }
        drmModeFreeObjectProperties(props);
        return true;
    }

    uint32_t Get(const char *name) const {
        auto it = ids.find(name);
        return (it != ids.end()) ? it->second : 0;
    }

    uint64_t GetEnum(const char *prop_name, const char *enum_name, uint64_t fallback) const {
        auto it = enums.find(prop_name);
        if (it == enums.end()) return fallback;
        auto eit = it->second.find(enum_name);
        return (eit != it->second.end()) ? eit->second : fallback;
    }
};

struct DrmPlaneInfo {
    uint32_t id = 0;
    uint32_t type = 0;
    DrmPropMap props;
    std::vector<uint32_t> formats;
    uint64_t blend_none = 2;
    uint64_t blend_premult = 0;
    uint64_t blend_cov = 1;
    uint64_t rot_0 = 1;

    bool SupportsFourcc(uint32_t fourcc) const {
        return std::find(formats.begin(), formats.end(), fourcc) != formats.end();
    }
};

struct CachedFb {
    uint64_t backing_store = 0;
    uint32_t fb_id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fourcc = 0;
    uint32_t handles[4] = {0, 0, 0, 0};
};

struct HwcLayerState {
    hwc2_layer_t id = 0;
    int32_t comp_type = HWC2_COMPOSITION_CLIENT;
    int32_t validated_type = HWC2_COMPOSITION_CLIENT;
    buffer_handle_t buffer = nullptr;
    int acquire_fence = -1;
    int release_fence = -1;
    int32_t blend_mode = HWC2_BLEND_MODE_NONE;
    int32_t dataspace = HAL_DATASPACE_UNKNOWN;
    hwc_rect_t display_frame{0, 0, 0, 0};
    hwc_frect_t source_crop{0.f, 0.f, 0.f, 0.f};
    float plane_alpha = 1.0f;
    int32_t transform = 0;
    uint32_t z_order = 0;

    ~HwcLayerState() {
        if (acquire_fence >= 0) close(acquire_fence);
        if (release_fence >= 0) close(release_fence);
    }
};

struct LayerCandidate {
    HwcLayerState *layer = nullptr;
    bool eligible = false;
    bool clipped_out = false;
    CachedFb fb{};
    int32_t crtc_x = 0, crtc_y = 0;
    uint32_t crtc_w = 0, crtc_h = 0;
    uint64_t src_x = 0, src_y = 0, src_w = 0, src_h = 0;
    int32_t hwc_blend = HWC2_BLEND_MODE_NONE;
    uint64_t alpha = 65535;
};

struct PlannedPlane {
    size_t plane_idx = 0;
    uint32_t zpos = 1;
    bool is_client_target = false;
    hwc2_layer_t layer_id = 0;
    CachedFb fb{};
    int32_t crtc_x = 0, crtc_y = 0;
    uint32_t crtc_w = 0, crtc_h = 0;
    uint64_t src_x = 0, src_y = 0, src_w = 0, src_h = 0;
    int32_t hwc_blend = HWC2_BLEND_MODE_PREMULTIPLIED;
    uint64_t alpha = 65535;
};


static int DupFence(int fd) {
    return (fd >= 0) ? dup(fd) : -1;
}

static bool IsSupportedRgbFourcc(uint32_t fourcc) {
    switch (fourcc) {
        case DRM_FORMAT_ARGB8888:
        case DRM_FORMAT_ABGR8888:
        case DRM_FORMAT_RGBA8888:
        case DRM_FORMAT_BGRA8888:
        case DRM_FORMAT_XRGB8888:
        case DRM_FORMAT_XBGR8888:
        case DRM_FORMAT_RGBX8888:
        case DRM_FORMAT_BGRX8888:
        case DRM_FORMAT_RGB888:
        case DRM_FORMAT_BGR888:
        case DRM_FORMAT_RGB565:
        case DRM_FORMAT_BGR565:
            return true;
        default:
            return false;
    }
}

class MsmHwcDevice : public hwc2_device_t {
  public:
    explicit MsmHwcDevice(const hw_module_t *mod) {
        memset(static_cast<hwc2_device_t *>(this), 0, sizeof(hwc2_device_t));
        common.tag = HARDWARE_DEVICE_TAG;
        common.version = HWC_DEVICE_API_VERSION_2_0;
        common.module = const_cast<hw_module_t *>(mod);
        common.close = HookClose;
        getCapabilities = HookGetCapabilities;
        getFunction = HookGetFunction;
    }

    ~MsmHwcDevice() { Shutdown(); }

    bool Init() {
        const hw_module_t *mod = nullptr;
        int ret = hw_get_module(GRALLOC_HARDWARE_MODULE_ID, &mod);
        if (ret != 0 || !mod) {
            ALOGE("hw_get_module(gralloc) failed: %d", ret);
            return false;
        }
        gralloc_ = reinterpret_cast<const gralloc_module_t *>(mod);
        gralloc_has_perform_ =
            (mod->module_api_version < HARDWARE_MODULE_API_VERSION(1, 0)) &&
            (gralloc_->perform != nullptr);
        ALOGI("Using gralloc module: %s (api=0x%x, perform=%d)",
              mod->name ? mod->name : "(null)", mod->module_api_version,
              gralloc_has_perform_ ? 1 : 0);

        for (int i = 0; i < 16; ++i) {
            char path[32];
            snprintf(path, sizeof(path), "/dev/dri/card%d", i);
            int fd = open(path, O_RDWR | O_CLOEXEC);
            if (fd < 0) continue;

            drmVersionPtr ver = drmGetVersion(fd);
            bool is_msm = (ver && ver->name && strcmp(ver->name, "msm") == 0);
            if (ver) drmFreeVersion(ver);
            if (!is_msm) {
                close(fd);
                continue;
            }
            if (InitDrm(fd)) {
                ALOGI("Initialized multi-plane KMS HWC2 on %s (%ux%u @ %d ns, %zu hw planes)",
                      path, width_, height_, vsync_period_ns_, planes_.size());
                vsync_thread_ = std::thread(&MsmHwcDevice::VsyncLoop, this);
                return true;
            }
            close(fd);
        }
        ALOGE("Failed to find initialized msm DRM card node");
        return false;
    }

  private:
    bool InitDrm(int fd) {
        if (drmSetClientCap(fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0 ||
            drmSetClientCap(fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
            ALOGE("DRM atomic/universal planes cap failed: %s", strerror(errno));
            return false;
        }

        drmModeRes *res = drmModeGetResources(fd);
        if (!res) return false;

        drmModeConnector *conn = nullptr;
        for (int i = 0; i < res->count_connectors; ++i) {
            drmModeConnector *c = drmModeGetConnector(fd, res->connectors[i]);
            if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
                conn = c;
                break;
            }
            if (c) drmModeFreeConnector(c);
        }
        if (!conn) {
            drmModeFreeResources(res);
            return false;
        }

        drmModeModeInfo *best = &conn->modes[0];
        for (int i = 0; i < conn->count_modes; ++i) {
            if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
                best = &conn->modes[i];
                break;
            }
        }
        mode_ = *best;
        conn_id_ = conn->connector_id;
        width_ = mode_.hdisplay;
        height_ = mode_.vdisplay;

        if (mode_.clock > 0 && mode_.htotal > 0 && mode_.vtotal > 0) {
            uint64_t period = (static_cast<uint64_t>(mode_.htotal) *
                               static_cast<uint64_t>(mode_.vtotal) * 1000000ULL) /
                              static_cast<uint64_t>(mode_.clock);
            vsync_period_ns_ = static_cast<int32_t>(period);
        } else {
            vsync_period_ns_ = 16666667;
        }
        if (conn->mmWidth > 0 && conn->mmHeight > 0) {
            dpi_x_ = static_cast<int32_t>(roundf(width_ * 25.4f / conn->mmWidth * 1000.0f));
            dpi_y_ = static_cast<int32_t>(roundf(height_ * 25.4f / conn->mmHeight * 1000.0f));
        } else {
            dpi_x_ = 409000;
            dpi_y_ = 409000;
        }

        uint32_t enc_id = conn->encoder_id ? conn->encoder_id : (conn->count_encoders ? conn->encoders[0] : 0);
        uint32_t crtc_mask = 0x1;
        uint32_t chosen_crtc = 0;
        if (enc_id) {
            drmModeEncoder *enc = drmModeGetEncoder(fd, enc_id);
            if (enc) {
                chosen_crtc = enc->crtc_id;
                crtc_mask = enc->possible_crtcs ? enc->possible_crtcs : 0x1;
                drmModeFreeEncoder(enc);
            }
        }
        int crtc_pipe = 0;
        for (int i = 0; i < res->count_crtcs; ++i) {
            if ((chosen_crtc && res->crtcs[i] == chosen_crtc) ||
                (!chosen_crtc && (crtc_mask & (1U << i)))) {
                crtc_id_ = res->crtcs[i];
                crtc_pipe = i;
                break;
            }
        }
        drmModeFreeConnector(conn);
        drmModeFreeResources(res);
        if (!crtc_id_) return false;

        planes_.clear();
        drmModePlaneRes *pres = drmModeGetPlaneResources(fd);
        if (!pres) return false;
        for (uint32_t i = 0; i < pres->count_planes; ++i) {
            drmModePlane *p = drmModeGetPlane(fd, pres->planes[i]);
            if (!p) continue;
            if (p->possible_crtcs & (1U << crtc_pipe)) {
                DrmPlaneInfo info;
                info.id = p->plane_id;
                std::unordered_map<uint32_t, uint64_t> cur_vals;
                if (info.props.Load(fd, p->plane_id, DRM_MODE_OBJECT_PLANE, &cur_vals)) {
                    uint32_t type_id = info.props.Get("type");
                    uint64_t type_val = (type_id && cur_vals.count(type_id)) ? cur_vals[type_id] : DRM_PLANE_TYPE_OVERLAY;
                    info.type = static_cast<uint32_t>(type_val);
                    if (info.type == DRM_PLANE_TYPE_PRIMARY || info.type == DRM_PLANE_TYPE_OVERLAY) {
                        info.formats.assign(p->formats, p->formats + p->count_formats);
                        info.blend_none = info.props.GetEnum("pixel blend mode", "None", 2);
                        info.blend_premult = info.props.GetEnum("pixel blend mode", "Pre-multiplied", 0);
                        info.blend_cov = info.props.GetEnum("pixel blend mode", "Coverage", 1);
                        info.rot_0 = info.props.GetEnum("rotation", "rotate-0", 1);
                        planes_.push_back(std::move(info));
                    }
                }
            }
            drmModeFreePlane(p);
        }
        drmModeFreePlaneResources(pres);

        std::sort(planes_.begin(), planes_.end(), [](const DrmPlaneInfo &a, const DrmPlaneInfo &b) {
            if (a.type != b.type) return a.type == DRM_PLANE_TYPE_PRIMARY;
            return a.id < b.id;
        });
        if (planes_.empty() || planes_[0].type != DRM_PLANE_TYPE_PRIMARY) return false;
        primary_plane_id_ = planes_[0].id;

        conn_props_.Load(fd, conn_id_, DRM_MODE_OBJECT_CONNECTOR);
        crtc_props_.Load(fd, crtc_id_, DRM_MODE_OBJECT_CRTC);

        if (drmModeCreatePropertyBlob(fd, &mode_, sizeof(mode_), &mode_blob_id_) != 0) {
            ALOGE("drmModeCreatePropertyBlob failed: %s", strerror(errno));
            return false;
        }

        drm_fd_ = fd;
        return true;
    }

    void Shutdown() {
        {
            std::lock_guard<std::mutex> lk(vsync_mtx_);
            stop_vsync_ = true;
            vsync_enabled_ = false;
        }
        vsync_cv_.notify_all();
        if (vsync_thread_.joinable()) vsync_thread_.join();

        std::lock_guard<std::mutex> lk(mtx_);
        layers_.clear();
        if (client_acquire_fence_ >= 0) close(client_acquire_fence_);
        client_acquire_fence_ = -1;
        if (last_present_fence_ >= 0) close(last_present_fence_);
        last_present_fence_ = -1;
        for (auto &kv : release_layers_) {
            if (kv.second >= 0) close(kv.second);
        }
        release_layers_.clear();
        ClearFbCacheLocked();
        if (mode_blob_id_ && drm_fd_ >= 0) drmModeDestroyPropertyBlob(drm_fd_, mode_blob_id_);
        if (drm_fd_ >= 0) close(drm_fd_);
        drm_fd_ = -1;
    }

    void VsyncLoop() {
        while (true) {
            HWC2_PFN_VSYNC cb = nullptr;
            hwc2_callback_data_t cb_data = nullptr;
            {
                std::unique_lock<std::mutex> lk(vsync_mtx_);
                vsync_cv_.wait(lk, [&] { return stop_vsync_ || (vsync_enabled_ && vsync_cb_); });
                if (stop_vsync_) break;
                cb = vsync_cb_;
                cb_data = vsync_data_;
            }

            drmVBlank vbl;
            memset(&vbl, 0, sizeof(vbl));
            vbl.request.type = DRM_VBLANK_RELATIVE;
            vbl.request.sequence = 1;
            int ret = drmWaitVBlank(drm_fd_, &vbl);

            int64_t ts = 0;
            if (ret == 0) {
                ts = static_cast<int64_t>(vbl.reply.tval_sec) * 1000000000LL +
                     static_cast<int64_t>(vbl.reply.tval_usec) * 1000LL;
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                int64_t mono_ns = static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec;
                if (ts <= 0 || llabs(mono_ns - ts) > 100000000LL) {
                    ts = mono_ns;
                }
            } else {
                struct timespec req{0, vsync_period_ns_};
                nanosleep(&req, nullptr);
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                ts = static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec;
            }

            bool still_enabled = false;
            {
                std::lock_guard<std::mutex> lk(vsync_mtx_);
                still_enabled = vsync_enabled_ && !stop_vsync_;
                cb = vsync_cb_;
                cb_data = vsync_data_;
            }
            if (still_enabled && cb) {
                cb(cb_data, kPrimaryDisplay, ts);
            }
        }
    }

    void RetainGemHandlesLocked(const CachedFb &fb) {
        uint32_t seen[4] = {0, 0, 0, 0};
        for (int i = 0; i < 4; ++i) {
            uint32_t h = fb.handles[i];
            if (!h) continue;
            bool dup_h = false;
            for (int j = 0; j < i; ++j) {
                if (seen[j] == h) { dup_h = true; break; }
            }
            if (!dup_h) {
                gem_handle_refs_[h]++;
                seen[i] = h;
            }
        }
    }

    void ReleaseGemHandlesLocked(const CachedFb &fb, bool had_retained_ref) {
        if (drm_fd_ < 0) return;
        if (fb.fb_id) drmModeRmFB(drm_fd_, fb.fb_id);
        uint32_t closed[4] = {0, 0, 0, 0};
        for (int i = 0; i < 4; ++i) {
            uint32_t h = fb.handles[i];
            if (!h) continue;
            bool dup_h = false;
            for (int j = 0; j < i; ++j) {
                if (closed[j] == h) { dup_h = true; break; }
            }
            if (!dup_h) {
                bool should_close = true;
                if (had_retained_ref) {
                    auto it = gem_handle_refs_.find(h);
                    if (it != gem_handle_refs_.end()) {
                        if (--(it->second) > 0) {
                            should_close = false;
                        } else {
                            gem_handle_refs_.erase(it);
                        }
                    }
                }
                if (should_close) {
                    struct drm_gem_close arg{h, 0};
                    drmIoctl(drm_fd_, DRM_IOCTL_GEM_CLOSE, &arg);
                }
                closed[i] = h;
            }
        }
    }

    bool IsFbPinnedLocked(uint32_t fb_id) const {
        if (!fb_id) return false;
        if (fb_id == last_power_fb_id_) return true;
        if (active_fb_ids_.count(fb_id) || prev_fb_ids_.count(fb_id)) return true;
        return false;
    }

    void TrimFbCacheLocked() {
        if (fb_lru_.size() <= kMaxFbCacheSize) return;
        auto it = fb_lru_.end();
        while (fb_lru_.size() > kMaxFbCacheSize && it != fb_lru_.begin()) {
            --it;
            if (IsFbPinnedLocked(it->fb_id)) continue;
            CachedFb victim = *it;
            it = fb_lru_.erase(it);
            ReleaseGemHandlesLocked(victim, true);
        }
    }

    void ClearFbCacheLocked() {
        for (auto &fb : fb_lru_) {
            ReleaseGemHandlesLocked(fb, true);
        }
        fb_lru_.clear();
        for (auto &fb : untracked_fbs_) {
            ReleaseGemHandlesLocked(fb, true);
        }
        untracked_fbs_.clear();
        for (auto &fb : prev_untracked_fbs_) {
            ReleaseGemHandlesLocked(fb, true);
        }
        prev_untracked_fbs_.clear();
        gem_handle_refs_.clear();
    }

    bool ImportOrLookupFbLocked(buffer_handle_t handle, CachedFb *out_fb,
                                cros_gralloc0_buffer_info *out_info = nullptr,
                                uint32_t *out_bw = nullptr, uint32_t *out_bh = nullptr) {
        if (!handle || !gralloc_) return false;

        uint64_t store = 0;
        bool has_store = false;
        cros_gralloc0_buffer_info info{};
        uint32_t w = width_, h = height_;

        if (TryParseQcomPrivateHandle(handle, width_, height_, &store, &has_store,
                                      &info, &w, &h)) {
            // Parsed QTI private_handle_t natively
        } else if (IsQcomPrivateHandle(handle) || !gralloc_has_perform_) {
            return false;
        } else {
            has_store = (gralloc_->perform(gralloc_, CROS_GRALLOC_DRM_GET_BACKING_STORE,
                                           handle, &store) == 0 && store != 0);
            if (gralloc_->perform(gralloc_, CROS_GRALLOC_DRM_GET_BUFFER_INFO, handle, &info) != 0) {
                return false;
            }
            gralloc_->perform(gralloc_, CROS_GRALLOC_DRM_GET_DIMENSIONS, handle, &w, &h);
        }

        if (out_info) *out_info = info;
        if (out_bw) *out_bw = w;
        if (out_bh) *out_bh = h;

        if (has_store) {
            for (auto it = fb_lru_.begin(); it != fb_lru_.end(); ++it) {
                if (it->backing_store == store && it->fourcc == info.drm_fourcc) {
                    *out_fb = *it;
                    fb_lru_.splice(fb_lru_.begin(), fb_lru_, it);
                    return true;
                }
            }
        }

        if (info.num_fds <= 0 || info.fds[0] < 0 || w == 0 || h == 0) {
            return false;
        }
        if (info.modifier != 0 || !IsSupportedRgbFourcc(info.drm_fourcc)) {
            return false;
        }

        CachedFb fb;
        fb.backing_store = store;
        fb.width = w;
        fb.height = h;
        fb.fourcc = info.drm_fourcc;
        uint32_t pitches[4] = {0, 0, 0, 0};
        uint32_t offsets[4] = {0, 0, 0, 0};
        for (int i = 0; i < info.num_fds && i < 4; ++i) {
            if (drmPrimeFDToHandle(drm_fd_, info.fds[i], &fb.handles[i]) != 0) {
                ALOGE("drmPrimeFDToHandle failed: %s", strerror(errno));
                for (int j = 0; j < i; ++j) fb.handles[j] = 0;
                return false;
            }
            pitches[i] = info.stride[i];
            offsets[i] = info.offset[i];
        }

        int ret = drmModeAddFB2(drm_fd_, w, h, info.drm_fourcc,
                                fb.handles, pitches, offsets, &fb.fb_id, 0);
        if (ret != 0) {
            ALOGE("drmModeAddFB2(%ux%u, fourcc=0x%x, stride=%u) failed: %s",
                  w, h, info.drm_fourcc, pitches[0], strerror(errno));
            fb.fb_id = 0;
            // Do not close shared prime handles unless unreferenced
            RetainGemHandlesLocked(fb);
            ReleaseGemHandlesLocked(fb, true);
            return false;
        }

        RetainGemHandlesLocked(fb);
        *out_fb = fb;
        if (has_store) {
            fb_lru_.push_front(fb);
            TrimFbCacheLocked();
        } else {
            untracked_fbs_.push_back(fb);
        }
        return true;
    }

    static uint64_t MapBlendMode(const DrmPlaneInfo &pl, int32_t hwc_blend) {
        switch (hwc_blend) {
            case HWC2_BLEND_MODE_NONE: return pl.blend_none;
            case HWC2_BLEND_MODE_COVERAGE: return pl.blend_cov;
            case HWC2_BLEND_MODE_PREMULTIPLIED:
            default:
                return pl.blend_premult;
        }
    }

    bool EvaluateLayerCandidateLocked(HwcLayerState *L, LayerCandidate *out) {
        *out = LayerCandidate{};
        out->layer = L;
        if (!color_transform_identity_) return false;
        if (!L->buffer) return false;
        if (L->comp_type == HWC2_COMPOSITION_CLIENT ||
            L->comp_type == HWC2_COMPOSITION_SOLID_COLOR ||
            L->comp_type == HWC2_COMPOSITION_SIDEBAND ||
            L->comp_type == HWC2_COMPOSITION_CURSOR) {
            return false;
        }
        if (L->transform != 0) return false;
        if (L->blend_mode != HWC2_BLEND_MODE_NONE &&
            L->blend_mode != HWC2_BLEND_MODE_PREMULTIPLIED &&
            L->blend_mode != HWC2_BLEND_MODE_COVERAGE) {
            return false;
        }

        int32_t df_l = L->display_frame.left;
        int32_t df_t = L->display_frame.top;
        int32_t df_r = L->display_frame.right;
        int32_t df_b = L->display_frame.bottom;
        if (df_r <= df_l || df_b <= df_t) {
            out->eligible = true;
            out->clipped_out = true;
            return true;
        }

        float sc_l = L->source_crop.left;
        float sc_t = L->source_crop.top;
        float sc_r = L->source_crop.right;
        float sc_b = L->source_crop.bottom;
        if (sc_r <= sc_l || sc_b <= sc_t) return false;

        int32_t cl_l = std::max<int32_t>(df_l, 0);
        int32_t cl_t = std::max<int32_t>(df_t, 0);
        int32_t cl_r = std::min<int32_t>(df_r, static_cast<int32_t>(width_));
        int32_t cl_b = std::min<int32_t>(df_b, static_cast<int32_t>(height_));
        if (cl_r <= cl_l || cl_b <= cl_t) {
            out->eligible = true;
            out->clipped_out = true;
            return true;
        }

        cros_gralloc0_buffer_info info{};
        uint32_t bw = 0, bh = 0;
        CachedFb fb;
        if (!ImportOrLookupFbLocked(L->buffer, &fb, &info, &bw, &bh)) {
            return false;
        }
        if (sc_l < -0.01f || sc_t < -0.01f ||
            sc_r > static_cast<float>(bw) + 0.01f ||
            sc_b > static_cast<float>(bh) + 0.01f) {
            return false;
        }
        sc_l = std::max(0.0f, sc_l);
        sc_t = std::max(0.0f, sc_t);
        sc_r = std::min(static_cast<float>(bw), sc_r);
        sc_b = std::min(static_cast<float>(bh), sc_b);

        float df_w = static_cast<float>(df_r - df_l);
        float df_h = static_cast<float>(df_b - df_t);
        float sc_w = sc_r - sc_l;
        float sc_h = sc_b - sc_t;
        float c_sc_l = sc_l + static_cast<float>(cl_l - df_l) * sc_w / df_w;
        float c_sc_t = sc_t + static_cast<float>(cl_t - df_t) * sc_h / df_h;
        float c_sc_r = sc_r - static_cast<float>(df_r - cl_r) * sc_w / df_w;
        float c_sc_b = sc_b - static_cast<float>(df_b - cl_b) * sc_h / df_h;

        float eff_sw = c_sc_r - c_sc_l;
        float eff_sh = c_sc_b - c_sc_t;
        float eff_dw = static_cast<float>(cl_r - cl_l);
        float eff_dh = static_cast<float>(cl_b - cl_t);
        if (eff_sw <= 0.01f || eff_sh <= 0.01f || eff_dw < 1.0f || eff_dh < 1.0f) return false;
        if (eff_dw < eff_sw * 0.125f || eff_dw > eff_sw * 8.0f ||
            eff_dh < eff_sh * 0.125f || eff_dh > eff_sh * 8.0f) {
            return false;
        }

        out->eligible = true;
        out->clipped_out = false;
        out->fb = fb;
        out->crtc_x = cl_l;
        out->crtc_y = cl_t;
        out->crtc_w = static_cast<uint32_t>(cl_r - cl_l);
        out->crtc_h = static_cast<uint32_t>(cl_b - cl_t);
        out->src_x = static_cast<uint64_t>(llroundf(c_sc_l * 65536.0f));
        out->src_y = static_cast<uint64_t>(llroundf(c_sc_t * 65536.0f));
        out->src_w = static_cast<uint64_t>(llroundf(eff_sw * 65536.0f));
        out->src_h = static_cast<uint64_t>(llroundf(eff_sh * 65536.0f));
        if (out->src_w == 0 || out->src_h == 0) return false;
        out->hwc_blend = L->blend_mode;
        float a = std::clamp(L->plane_alpha, 0.0f, 1.0f);
        out->alpha = static_cast<uint64_t>(llroundf(a * 65535.0f));
        return true;
    }

    drmModeAtomicReqPtr BuildAtomicReqLocked(const std::vector<PlannedPlane> &plan,
                                             const std::vector<int> *acquire_fences,
                                             int32_t *out_fence_ptr,
                                             bool include_modeset,
                                             bool force_disable_unused) const {
        drmModeAtomicReqPtr req = drmModeAtomicAlloc();
        if (!req) return nullptr;

        if (include_modeset) {
            drmModeAtomicAddProperty(req, conn_id_, conn_props_.Get("CRTC_ID"), crtc_id_);
            drmModeAtomicAddProperty(req, crtc_id_, crtc_props_.Get("MODE_ID"), mode_blob_id_);
            drmModeAtomicAddProperty(req, crtc_id_, crtc_props_.Get("ACTIVE"), 1);
        }

        if (out_fence_ptr) {
            uint32_t out_fence_prop = crtc_props_.Get("OUT_FENCE_PTR");
            if (out_fence_prop) {
                drmModeAtomicAddProperty(req, crtc_id_, out_fence_prop,
                                         reinterpret_cast<uint64_t>(out_fence_ptr));
            }
        }

        std::unordered_set<uint32_t> active_planes;
        for (size_t i = 0; i < plan.size(); ++i) {
            const auto &p = plan[i];
            const auto &pl = planes_[p.plane_idx];
            active_planes.insert(pl.id);

            drmModeAtomicAddProperty(req, pl.id, pl.props.Get("FB_ID"), p.fb.fb_id);
            drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_ID"), crtc_id_);
            drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_X"),
                                     static_cast<uint64_t>(static_cast<int64_t>(p.crtc_x)));
            drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_Y"),
                                     static_cast<uint64_t>(static_cast<int64_t>(p.crtc_y)));
            drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_W"), p.crtc_w);
            drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_H"), p.crtc_h);
            drmModeAtomicAddProperty(req, pl.id, pl.props.Get("SRC_X"), p.src_x);
            drmModeAtomicAddProperty(req, pl.id, pl.props.Get("SRC_Y"), p.src_y);
            drmModeAtomicAddProperty(req, pl.id, pl.props.Get("SRC_W"), p.src_w);
            drmModeAtomicAddProperty(req, pl.id, pl.props.Get("SRC_H"), p.src_h);

            if (uint32_t zp = pl.props.Get("zpos")) {
                drmModeAtomicAddProperty(req, pl.id, zp, p.zpos);
            }
            if (uint32_t bp = pl.props.Get("pixel blend mode")) {
                drmModeAtomicAddProperty(req, pl.id, bp, MapBlendMode(pl, p.hwc_blend));
            }
            if (uint32_t ap = pl.props.Get("alpha")) {
                drmModeAtomicAddProperty(req, pl.id, ap, p.alpha);
            }
            if (uint32_t rp = pl.props.Get("rotation")) {
                drmModeAtomicAddProperty(req, pl.id, rp, pl.rot_0);
            }
            if (acquire_fences && (*acquire_fences)[i] >= 0) {
                if (uint32_t ifp = pl.props.Get("IN_FENCE_FD")) {
                    drmModeAtomicAddProperty(req, pl.id, ifp,
                                             static_cast<uint64_t>((*acquire_fences)[i]));
                }
            }
        }

        for (const auto &pl : planes_) {
            if (active_planes.count(pl.id)) continue;
            if (force_disable_unused || prev_enabled_plane_ids_.count(pl.id)) {
                drmModeAtomicAddProperty(req, pl.id, pl.props.Get("FB_ID"), 0);
                drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_ID"), 0);
            }
        }

        return req;
    }

    bool TestPlanLocked(const std::vector<PlannedPlane> &plan) const {
        if (plan.empty()) return true;
        for (const auto &p : plan) {
            if (p.plane_idx >= planes_.size() || !p.fb.fb_id) return false;
            if (!planes_[p.plane_idx].SupportsFourcc(p.fb.fourcc)) return false;
        }
        bool need_modeset = !crtc_active_;
        drmModeAtomicReqPtr req = BuildAtomicReqLocked(plan, nullptr, nullptr, need_modeset, true);
        if (!req) return false;
        uint32_t flags = DRM_MODE_ATOMIC_TEST_ONLY | (need_modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : 0);
        int ret = drmModeAtomicCommit(drm_fd_, req, flags, nullptr);
        drmModeAtomicFree(req);
        return ret == 0;
    }

    int32_t CommitPlanLocked(const std::vector<PlannedPlane> &plan,
                             const std::vector<int> &acquire_fences,
                             int32_t *out_present_fence) {
        *out_present_fence = -1;
        bool need_modeset = !crtc_active_;
        int32_t out_fence = -1;
        drmModeAtomicReqPtr req = BuildAtomicReqLocked(
            plan, &acquire_fences, &out_fence, need_modeset, need_modeset);
        if (!req) return HWC2_ERROR_NO_RESOURCES;

        uint32_t flags = need_modeset ? DRM_MODE_ATOMIC_ALLOW_MODESET : DRM_MODE_ATOMIC_NONBLOCK;
        int ret = drmModeAtomicCommit(drm_fd_, req, flags, nullptr);
        if (ret == -EBUSY && !(flags & DRM_MODE_ATOMIC_ALLOW_MODESET)) {
            if (last_present_fence_ >= 0) {
                struct pollfd pfd{last_present_fence_, POLLIN, 0};
                poll(&pfd, 1, 32);
            } else {
                usleep(1000);
            }
            if (out_fence >= 0) close(out_fence);
            out_fence = -1;
            ret = drmModeAtomicCommit(drm_fd_, req, DRM_MODE_ATOMIC_NONBLOCK, nullptr);
            if (ret == -EBUSY) {
                if (out_fence >= 0) close(out_fence);
                out_fence = -1;
                ret = drmModeAtomicCommit(drm_fd_, req, 0, nullptr);
            }
        }
        drmModeAtomicFree(req);

        if (ret != 0) {
            ALOGE("drmModeAtomicCommit(flags=0x%x, planes=%zu) failed: %s",
                  flags, plan.size(), strerror(errno));
            if (out_fence >= 0) close(out_fence);
            return HWC2_ERROR_NO_RESOURCES;
        }

        crtc_active_ = true;
        power_mode_ = HWC2_POWER_MODE_ON;

        prev_fb_ids_ = std::move(active_fb_ids_);
        active_fb_ids_.clear();
        prev_enabled_plane_ids_.clear();
        for (const auto &p : plan) {
            if (p.fb.fb_id) active_fb_ids_.insert(p.fb.fb_id);
            if (p.crtc_w == width_ && p.crtc_h == height_ &&
                p.hwc_blend == HWC2_BLEND_MODE_NONE && !last_power_fb_id_) {
                last_power_fb_id_ = p.fb.fb_id;
            }
            prev_enabled_plane_ids_.insert(planes_[p.plane_idx].id);
        }
        if (!plan.empty() && plan[0].fb.fb_id &&
            plan[0].fb.width == width_ && plan[0].fb.height == height_) {
            last_power_fb_id_ = plan[0].fb.fb_id;
        }

        for (auto &fb : prev_untracked_fbs_) {
            ReleaseGemHandlesLocked(fb, true);
        }
        prev_untracked_fbs_ = std::move(untracked_fbs_);
        untracked_fbs_.clear();
        TrimFbCacheLocked();

        if (last_present_fence_ >= 0) close(last_present_fence_);
        last_present_fence_ = DupFence(out_fence);

        *out_present_fence = out_fence;
        return HWC2_ERROR_NONE;
    }

    // ---- HWC2 Hooks ----
    static void HookGetCapabilities(hwc2_device_t *, uint32_t *outCount, int32_t *) {
        *outCount = 0;
    }

    static int HookClose(hw_device_t *dev) {
        delete static_cast<MsmHwcDevice *>(reinterpret_cast<hwc2_device_t *>(dev));
        return 0;
    }

    static MsmHwcDevice *Self(hwc2_device_t *dev) {
        return static_cast<MsmHwcDevice *>(dev);
    }

    static int32_t FnRegisterCallback(hwc2_device_t *dev, int32_t descriptor,
                                      hwc2_callback_data_t data, hwc2_function_pointer_t ptr) {
        auto *s = Self(dev);
        switch (descriptor) {
            case HWC2_CALLBACK_HOTPLUG: {
                auto fn = reinterpret_cast<HWC2_PFN_HOTPLUG>(ptr);
                {
                    std::lock_guard<std::mutex> lk(s->mtx_);
                    s->hotplug_cb_ = fn;
                    s->hotplug_data_ = data;
                }
                if (fn) fn(data, kPrimaryDisplay, HWC2_CONNECTION_CONNECTED);
                return HWC2_ERROR_NONE;
            }
            case HWC2_CALLBACK_REFRESH: {
                std::lock_guard<std::mutex> lk(s->mtx_);
                s->refresh_cb_ = reinterpret_cast<HWC2_PFN_REFRESH>(ptr);
                s->refresh_data_ = data;
                return HWC2_ERROR_NONE;
            }
            case HWC2_CALLBACK_VSYNC: {
                std::lock_guard<std::mutex> lk(s->vsync_mtx_);
                s->vsync_cb_ = reinterpret_cast<HWC2_PFN_VSYNC>(ptr);
                s->vsync_data_ = data;
                s->vsync_cv_.notify_all();
                return HWC2_ERROR_NONE;
            }
            default:
                return HWC2_ERROR_BAD_PARAMETER;
        }
    }

    static void FnDump(hwc2_device_t *dev, uint32_t *outSize, char *outBuffer) {
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        if (!outBuffer) {
            char buf[256];
            snprintf(buf, sizeof(buf),
                     "MSM Multi-Plane Atomic DRM HWC2: %ux%u crtc=%u conn=%u planes=%zu active_plan=%zu client=%d\n",
                     s->width_, s->height_, s->crtc_id_, s->conn_id_,
                     s->planes_.size(), s->plan_.size(), s->plan_has_client_ ? 1 : 0);
            s->last_dump_ = buf;
            *outSize = static_cast<uint32_t>(s->last_dump_.size());
        } else {
            uint32_t cp = std::min(*outSize, static_cast<uint32_t>(s->last_dump_.size()));
            memcpy(outBuffer, s->last_dump_.data(), cp);
            *outSize = cp;
        }
    }

    static int32_t FnCreateLayer(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t *outLayer) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        hwc2_layer_t id = s->next_layer_id_++;
        auto layer = std::make_unique<HwcLayerState>();
        layer->id = id;
        s->layers_[id] = std::move(layer);
        *outLayer = id;
        return HWC2_ERROR_NONE;
    }

    static int32_t FnDestroyLayer(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t layer) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        auto it = s->layers_.find(layer);
        if (it == s->layers_.end()) return HWC2_ERROR_BAD_LAYER;
        s->layers_.erase(it);
        s->validated_ = false;
        return HWC2_ERROR_NONE;
    }

    static int32_t FnGetActiveConfig(hwc2_device_t *, hwc2_display_t dpy, hwc2_config_t *outConfig) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        *outConfig = kDefaultConfig;
        return HWC2_ERROR_NONE;
    }

    static int32_t FnSetActiveConfig(hwc2_device_t *, hwc2_display_t dpy, hwc2_config_t cfg) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        return (cfg == kDefaultConfig) ? HWC2_ERROR_NONE : HWC2_ERROR_BAD_CONFIG;
    }

    static int32_t FnGetDisplayConfigs(hwc2_device_t *, hwc2_display_t dpy,
                                       uint32_t *outNum, hwc2_config_t *outConfigs) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        if (!outConfigs) {
            *outNum = 1;
            return HWC2_ERROR_NONE;
        }
        if (*outNum >= 1) {
            outConfigs[0] = kDefaultConfig;
            *outNum = 1;
        }
        return HWC2_ERROR_NONE;
    }

    static int32_t FnGetDisplayAttribute(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_config_t cfg,
                                         int32_t attr, int32_t *outVal) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        if (cfg != kDefaultConfig) return HWC2_ERROR_BAD_CONFIG;
        auto *s = Self(dev);
        switch (attr) {
            case HWC2_ATTRIBUTE_WIDTH: *outVal = static_cast<int32_t>(s->width_); return HWC2_ERROR_NONE;
            case HWC2_ATTRIBUTE_HEIGHT: *outVal = static_cast<int32_t>(s->height_); return HWC2_ERROR_NONE;
            case HWC2_ATTRIBUTE_VSYNC_PERIOD: *outVal = s->vsync_period_ns_; return HWC2_ERROR_NONE;
            case HWC2_ATTRIBUTE_DPI_X: *outVal = s->dpi_x_; return HWC2_ERROR_NONE;
            case HWC2_ATTRIBUTE_DPI_Y: *outVal = s->dpi_y_; return HWC2_ERROR_NONE;
            case HWC2_ATTRIBUTE_CONFIG_GROUP: *outVal = 0; return HWC2_ERROR_NONE;
            default: *outVal = -1; return HWC2_ERROR_BAD_PARAMETER;
        }
    }

    static int32_t FnGetDisplayName(hwc2_device_t *, hwc2_display_t dpy, uint32_t *outSize, char *outName) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        static const char kName[] = "MSM-DSI-1";
        if (!outName) {
            *outSize = sizeof(kName) - 1;
        } else {
            uint32_t n = std::min<uint32_t>(*outSize, sizeof(kName) - 1);
            memcpy(outName, kName, n);
            *outSize = n;
        }
        return HWC2_ERROR_NONE;
    }

    static int32_t FnGetDisplayType(hwc2_device_t *, hwc2_display_t dpy, int32_t *outType) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        *outType = HWC2_DISPLAY_TYPE_PHYSICAL;
        return HWC2_ERROR_NONE;
    }

    static int32_t FnGetDozeSupport(hwc2_device_t *, hwc2_display_t dpy, int32_t *outSupport) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        *outSupport = 0;
        return HWC2_ERROR_NONE;
    }

    static int32_t FnGetColorModes(hwc2_device_t *, hwc2_display_t dpy,
                                   uint32_t *outNum, int32_t *outModes) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        if (!outModes) {
            *outNum = 1;
        } else if (*outNum >= 1) {
            outModes[0] = HAL_COLOR_MODE_NATIVE;
            *outNum = 1;
        }
        return HWC2_ERROR_NONE;
    }

    static int32_t FnSetColorMode(hwc2_device_t *, hwc2_display_t dpy, int32_t mode) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        return (mode == HAL_COLOR_MODE_NATIVE) ? HWC2_ERROR_NONE : HWC2_ERROR_UNSUPPORTED;
    }

    static int32_t FnSetColorTransform(hwc2_device_t *dev, hwc2_display_t dpy,
                                       const float *, int32_t hint) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        s->color_transform_identity_ = (hint == HAL_COLOR_TRANSFORM_IDENTITY);
        return HWC2_ERROR_NONE;
    }

    static int32_t FnGetHdrCapabilities(hwc2_device_t *, hwc2_display_t dpy, uint32_t *outNum,
                                        int32_t *, float *maxLum, float *maxAvg, float *minLum) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        *outNum = 0;
        if (maxLum) *maxLum = 500.0f;
        if (maxAvg) *maxAvg = 500.0f;
        if (minLum) *minLum = 0.0f;
        return HWC2_ERROR_NONE;
    }

    static int32_t FnGetClientTargetSupport(hwc2_device_t *dev, hwc2_display_t dpy,
                                            uint32_t width, uint32_t height,
                                            int32_t format, int32_t) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        if (width != s->width_ || height != s->height_) return HWC2_ERROR_UNSUPPORTED;
        if (format == HAL_PIXEL_FORMAT_RGBA_8888 || format == HAL_PIXEL_FORMAT_RGBX_8888 ||
            format == HAL_PIXEL_FORMAT_BGRA_8888 || format == HAL_PIXEL_FORMAT_RGB_565) {
            return HWC2_ERROR_NONE;
        }
        return HWC2_ERROR_UNSUPPORTED;
    }

    static int32_t FnSetClientTarget(hwc2_device_t *dev, hwc2_display_t dpy, buffer_handle_t target,
                                       int32_t acquireFence, int32_t, hwc_region_t) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        s->client_target_ = target;
        if (s->client_acquire_fence_ >= 0 && s->client_acquire_fence_ != acquireFence) {
            close(s->client_acquire_fence_);
        }
        s->client_acquire_fence_ = acquireFence;
        return HWC2_ERROR_NONE;
    }

    static int32_t FnSetPowerMode(hwc2_device_t *dev, hwc2_display_t dpy, int32_t mode) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        if (mode == s->power_mode_) return HWC2_ERROR_NONE;
        if (mode == HWC2_POWER_MODE_OFF) {
            drmModeAtomicReqPtr req = drmModeAtomicAlloc();
            if (req) {
                drmModeAtomicAddProperty(req, s->crtc_id_, s->crtc_props_.Get("ACTIVE"), 0);
                drmModeAtomicCommit(s->drm_fd_, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
                drmModeAtomicFree(req);
            }
            s->crtc_active_ = false;
            s->power_mode_ = HWC2_POWER_MODE_OFF;
            s->prev_enabled_plane_ids_.clear();
            return HWC2_ERROR_NONE;
        }
        if (mode == HWC2_POWER_MODE_ON) {
            s->power_mode_ = HWC2_POWER_MODE_ON;
            if (!s->crtc_active_ && s->last_power_fb_id_) {
                drmModeAtomicReqPtr req = drmModeAtomicAlloc();
                if (req) {
                    const auto &pl = s->planes_[0];
                    drmModeAtomicAddProperty(req, s->conn_id_, s->conn_props_.Get("CRTC_ID"), s->crtc_id_);
                    drmModeAtomicAddProperty(req, s->crtc_id_, s->crtc_props_.Get("MODE_ID"), s->mode_blob_id_);
                    drmModeAtomicAddProperty(req, s->crtc_id_, s->crtc_props_.Get("ACTIVE"), 1);
                    drmModeAtomicAddProperty(req, pl.id, pl.props.Get("FB_ID"), s->last_power_fb_id_);
                    drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_ID"), s->crtc_id_);
                    drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_X"), 0);
                    drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_Y"), 0);
                    drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_W"), s->width_);
                    drmModeAtomicAddProperty(req, pl.id, pl.props.Get("CRTC_H"), s->height_);
                    drmModeAtomicAddProperty(req, pl.id, pl.props.Get("SRC_X"), 0);
                    drmModeAtomicAddProperty(req, pl.id, pl.props.Get("SRC_Y"), 0);
                    drmModeAtomicAddProperty(req, pl.id, pl.props.Get("SRC_W"), static_cast<uint64_t>(s->width_) << 16);
                    drmModeAtomicAddProperty(req, pl.id, pl.props.Get("SRC_H"), static_cast<uint64_t>(s->height_) << 16);
                    if (uint32_t zp = pl.props.Get("zpos")) drmModeAtomicAddProperty(req, pl.id, zp, 1);
                    if (uint32_t bp = pl.props.Get("pixel blend mode")) drmModeAtomicAddProperty(req, pl.id, bp, pl.blend_none);
                    if (uint32_t ap = pl.props.Get("alpha")) drmModeAtomicAddProperty(req, pl.id, ap, 65535);
                    for (size_t i = 1; i < s->planes_.size(); ++i) {
                        drmModeAtomicAddProperty(req, s->planes_[i].id, s->planes_[i].props.Get("FB_ID"), 0);
                        drmModeAtomicAddProperty(req, s->planes_[i].id, s->planes_[i].props.Get("CRTC_ID"), 0);
                    }
                    if (drmModeAtomicCommit(s->drm_fd_, req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr) == 0) {
                        s->crtc_active_ = true;
                        s->prev_enabled_plane_ids_.insert(pl.id);
                    }
                    drmModeAtomicFree(req);
                }
            }
            return HWC2_ERROR_NONE;
        }
        return HWC2_ERROR_UNSUPPORTED;
    }

    static int32_t FnSetVsyncEnabled(hwc2_device_t *dev, hwc2_display_t dpy, int32_t enabled) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        if (enabled != HWC2_VSYNC_ENABLE && enabled != HWC2_VSYNC_DISABLE) return HWC2_ERROR_BAD_PARAMETER;
        auto *s = Self(dev);
        {
            std::lock_guard<std::mutex> lk(s->vsync_mtx_);
            s->vsync_enabled_ = (enabled == HWC2_VSYNC_ENABLE);
        }
        s->vsync_cv_.notify_all();
        return HWC2_ERROR_NONE;
    }

    static int32_t FnValidateDisplay(hwc2_device_t *dev, hwc2_display_t dpy,
                                     uint32_t *outNumTypes, uint32_t *outNumRequests) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        s->changed_layers_.clear();
        s->plan_.clear();
        s->plan_has_client_ = false;

        std::vector<HwcLayerState *> sorted;
        sorted.reserve(s->layers_.size());
        for (auto &kv : s->layers_) {
            sorted.push_back(kv.second.get());
        }
        std::sort(sorted.begin(), sorted.end(), [](const HwcLayerState *a, const HwcLayerState *b) {
            if (a->z_order != b->z_order) return a->z_order < b->z_order;
            return a->id < b->id;
        });

        if (sorted.empty()) {
            s->validated_ = true;
            *outNumTypes = 0;
            *outNumRequests = 0;
            return HWC2_ERROR_NONE;
        }

        std::vector<LayerCandidate> cands(sorted.size());
        bool all_eligible = true;
        for (size_t i = 0; i < sorted.size(); ++i) {
            if (!s->EvaluateLayerCandidateLocked(sorted[i], &cands[i])) {
                all_eligible = false;
            }
        }

        auto build_device_plan = [&](int c_lo, int c_hi, const CachedFb *dummy_client_fb,
                                     std::vector<PlannedPlane> *out_plan) -> bool {
            out_plan->clear();
            size_t plane_cursor = 0;
            uint32_t z = 1;
            bool has_client = (c_lo <= c_hi);

            for (int i = 0; i < static_cast<int>(cands.size()); ++i) {
                if (has_client && i == c_lo) {
                    if (plane_cursor >= s->planes_.size()) return false;
                    PlannedPlane cp;
                    cp.plane_idx = plane_cursor++;
                    cp.zpos = z++;
                    cp.is_client_target = true;
                    cp.crtc_x = 0;
                    cp.crtc_y = 0;
                    cp.crtc_w = s->width_;
                    cp.crtc_h = s->height_;
                    cp.src_x = 0;
                    cp.src_y = 0;
                    cp.src_w = static_cast<uint64_t>(s->width_) << 16;
                    cp.src_h = static_cast<uint64_t>(s->height_) << 16;
                    cp.hwc_blend = (plane_cursor == 1) ? HWC2_BLEND_MODE_NONE : HWC2_BLEND_MODE_PREMULTIPLIED;
                    cp.alpha = 65535;
                    if (dummy_client_fb) cp.fb = *dummy_client_fb;
                    out_plan->push_back(cp);
                }
                if (has_client && i >= c_lo && i <= c_hi) continue;
                const auto &c = cands[i];
                if (!c.eligible) return false;
                if (c.clipped_out) continue;
                if (plane_cursor >= s->planes_.size()) return false;

                PlannedPlane p;
                p.plane_idx = plane_cursor++;
                p.zpos = z++;
                p.is_client_target = false;
                p.layer_id = c.layer->id;
                p.fb = c.fb;
                p.crtc_x = c.crtc_x;
                p.crtc_y = c.crtc_y;
                p.crtc_w = c.crtc_w;
                p.crtc_h = c.crtc_h;
                p.src_x = c.src_x;
                p.src_y = c.src_y;
                p.src_w = c.src_w;
                p.src_h = c.src_h;
                p.hwc_blend = c.hwc_blend;
                p.alpha = c.alpha;
                out_plan->push_back(p);
            }
            return true;
        };

        int max_pl = std::max(1, static_cast<int>(s->planes_.size()));
        int chosen_c_lo = 1;
        int chosen_c_hi = 0; // empty client span = All DEVICE
        bool found_plan = false;

        if (max_pl == 1 && sorted.size() > 1) {
            all_eligible = false;
        }
        if (all_eligible && static_cast<int>(sorted.size()) <= max_pl) {
            std::vector<PlannedPlane> try_plan;
            if (build_device_plan(1, 0, nullptr, &try_plan) && s->TestPlanLocked(try_plan)) {
                s->plan_ = std::move(try_plan);
                s->plan_has_client_ = false;
                found_plan = true;
            }
        }

        if (!found_plan) {
            // Find minimal contiguous span [c_lo..c_hi] of non-eligible layers, or try Mixed vs All-CLIENT
            CachedFb test_client_fb{};
            bool has_test_client_fb = false;
            if (s->client_target_) {
                has_test_client_fb = s->ImportOrLookupFbLocked(s->client_target_, &test_client_fb);
            }
            if (!has_test_client_fb) {
                for (const auto &c : cands) {
                    if (c.eligible && !c.clipped_out &&
                        c.fb.width == s->width_ && c.fb.height == s->height_) {
                        test_client_fb = c.fb;
                        has_test_client_fb = true;
                        break;
                    }
                }
            }

            int n = static_cast<int>(cands.size());
            int c_lo = n, c_hi = -1;
            for (int i = 0; i < n; ++i) {
                if (!cands[i].eligible) {
                    c_lo = std::min(c_lo, i);
                    c_hi = std::max(c_hi, i);
                }
            }
            if (max_pl >= 2 && has_test_client_fb && !(c_lo == 0 && c_hi == n - 1)) {
                int min_len = (c_lo <= c_hi) ? (c_hi - c_lo + 1) : 1;
                for (int len = min_len; len < n && !found_plan; ++len) {
                    int lo_min = (c_lo <= c_hi) ? std::max(0, c_hi - len + 1) : 0;
                    int lo_max = (c_lo <= c_hi) ? std::min(c_lo, n - len) : (n - len);
                    for (int lo = lo_min; lo <= lo_max; ++lo) {
                        int hi = lo + len - 1;
                        std::vector<PlannedPlane> try_plan;
                        if (build_device_plan(lo, hi, &test_client_fb, &try_plan) &&
                            static_cast<int>(try_plan.size()) <= max_pl &&
                            s->TestPlanLocked(try_plan)) {
                            s->plan_ = std::move(try_plan);
                            s->plan_has_client_ = true;
                            chosen_c_lo = lo;
                            chosen_c_hi = hi;
                            found_plan = true;
                            break;
                        }
                    }
                }
            }

            if (!found_plan) {
                // Full CLIENT fallback
                chosen_c_lo = 0;
                chosen_c_hi = n - 1;
                build_device_plan(chosen_c_lo, chosen_c_hi, nullptr, &s->plan_);
                s->plan_has_client_ = true;
            }
        }

        for (int i = 0; i < static_cast<int>(sorted.size()); ++i) {
            bool is_client = (chosen_c_lo <= chosen_c_hi && i >= chosen_c_lo && i <= chosen_c_hi);
            int32_t target_type = is_client ? HWC2_COMPOSITION_CLIENT : HWC2_COMPOSITION_DEVICE;
            sorted[i]->validated_type = target_type;
            if (sorted[i]->comp_type != target_type) {
                s->changed_layers_.push_back({sorted[i]->id, target_type});
            }
        }

        if (s->plan_has_client_ != s->last_logged_client_ ||
            s->plan_.size() != s->last_logged_planes_) {
            s->last_logged_client_ = s->plan_has_client_;
            s->last_logged_planes_ = s->plan_.size();
            ALOGI("HWC2 mode switch: total_layers=%zu planes=%zu has_client=%d",
                  sorted.size(), s->plan_.size(), s->plan_has_client_ ? 1 : 0);
        }

        s->validated_ = true;
        *outNumTypes = static_cast<uint32_t>(s->changed_layers_.size());
        *outNumRequests = 0;
        return s->changed_layers_.empty() ? HWC2_ERROR_NONE : HWC2_ERROR_HAS_CHANGES;
    }

    static int32_t FnGetChangedCompositionTypes(hwc2_device_t *dev, hwc2_display_t dpy,
                                                uint32_t *outNum, hwc2_layer_t *outLayers,
                                                int32_t *outTypes) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        if (!outLayers || !outTypes) {
            *outNum = static_cast<uint32_t>(s->changed_layers_.size());
            return HWC2_ERROR_NONE;
        }
        uint32_t n = std::min<uint32_t>(*outNum, static_cast<uint32_t>(s->changed_layers_.size()));
        for (uint32_t i = 0; i < n; ++i) {
            outLayers[i] = s->changed_layers_[i].first;
            outTypes[i] = s->changed_layers_[i].second;
        }
        *outNum = n;
        return HWC2_ERROR_NONE;
    }

    static int32_t FnAcceptDisplayChanges(hwc2_device_t *dev, hwc2_display_t dpy) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        for (auto &kv : s->layers_) {
            kv.second->comp_type = kv.second->validated_type;
        }
        return HWC2_ERROR_NONE;
    }

    static int32_t FnGetDisplayRequests(hwc2_device_t *, hwc2_display_t dpy,
                                        int32_t *outReqs, uint32_t *outNum,
                                        hwc2_layer_t *, int32_t *) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        if (outReqs) *outReqs = 0;
        if (outNum) *outNum = 0;
        return HWC2_ERROR_NONE;
    }

    static int32_t FnPresentDisplay(hwc2_device_t *dev, hwc2_display_t dpy,
                                    int32_t *outPresentFence) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        if (!s->validated_) return HWC2_ERROR_NOT_VALIDATED;

        *outPresentFence = -1;

        std::vector<PlannedPlane> commit_plan;
        commit_plan.reserve(s->plan_.size());
        std::vector<int> acq_fences;
        acq_fences.reserve(s->plan_.size());
        std::vector<hwc2_layer_t> presented_dev_layers;
        presented_dev_layers.reserve(s->plan_.size());

        bool ready = true;
        for (const auto &p : s->plan_) {
            PlannedPlane out_p = p;
            int acq = -1;
            if (p.is_client_target) {
                if (!s->client_target_ ||
                    !s->ImportOrLookupFbLocked(s->client_target_, &out_p.fb)) {
                    ready = false;
                    break;
                }
                acq = s->client_acquire_fence_;
                s->client_acquire_fence_ = -1;
            } else {
                auto it = s->layers_.find(p.layer_id);
                if (it == s->layers_.end() || !it->second->buffer ||
                    !s->ImportOrLookupFbLocked(it->second->buffer, &out_p.fb)) {
                    ready = false;
                    break;
                }
                acq = it->second->acquire_fence;
                it->second->acquire_fence = -1;
                presented_dev_layers.push_back(p.layer_id);
            }
            commit_plan.push_back(out_p);
            acq_fences.push_back(acq);
        }

        if (!ready || commit_plan.empty()) {
            for (int f : acq_fences) {
                if (f >= 0) close(f);
            }
            if (!s->plan_has_client_ && s->client_target_) {
                // Last-resort fallback to client target if validated device buffer vanished
                CachedFb fb{};
                if (s->ImportOrLookupFbLocked(s->client_target_, &fb)) {
                    PlannedPlane cp{};
                    cp.plane_idx = 0;
                    cp.zpos = 1;
                    cp.is_client_target = true;
                    cp.fb = fb;
                    cp.crtc_w = s->width_;
                    cp.crtc_h = s->height_;
                    cp.src_w = static_cast<uint64_t>(fb.width) << 16;
                    cp.src_h = static_cast<uint64_t>(fb.height) << 16;
                    cp.hwc_blend = HWC2_BLEND_MODE_NONE;
                    cp.alpha = 65535;
                    int cf = s->client_acquire_fence_;
                    s->client_acquire_fence_ = -1;
                    int prev_present = DupFence(s->last_present_fence_);
                    int32_t err = s->CommitPlanLocked({cp}, {cf}, outPresentFence);
                    if (cf >= 0) close(cf);
                    for (auto &kv : s->release_layers_) {
                        if (kv.second >= 0) close(kv.second);
                    }
                    s->release_layers_.clear();
                    for (hwc2_layer_t id : s->prev_device_layers_) {
                        if (s->layers_.count(id)) {
                            int rf = DupFence(prev_present);
                            if (rf >= 0) s->release_layers_.push_back({id, rf});
                        }
                    }
                    if (prev_present >= 0) close(prev_present);
                    s->prev_device_layers_.clear();
                    return err;
                }
            }
            if (s->client_acquire_fence_ >= 0) {
                close(s->client_acquire_fence_);
                s->client_acquire_fence_ = -1;
            }
            return HWC2_ERROR_NONE;
        }

        int prev_present = DupFence(s->last_present_fence_);
        int32_t err = s->CommitPlanLocked(commit_plan, acq_fences, outPresentFence);
        for (int f : acq_fences) {
            if (f >= 0) close(f);
        }
        if (s->client_acquire_fence_ >= 0) {
            close(s->client_acquire_fence_);
            s->client_acquire_fence_ = -1;
        }

        for (auto &kv : s->release_layers_) {
            if (kv.second >= 0) close(kv.second);
        }
        s->release_layers_.clear();
        for (hwc2_layer_t id : s->prev_device_layers_) {
            if (s->layers_.count(id)) {
                int rf = DupFence(prev_present);
                if (rf >= 0) s->release_layers_.push_back({id, rf});
            }
        }
        if (prev_present >= 0) close(prev_present);
        s->prev_device_layers_ = std::move(presented_dev_layers);
        return err;
    }

    static int32_t FnGetReleaseFences(hwc2_device_t *dev, hwc2_display_t dpy, uint32_t *outNum,
                                      hwc2_layer_t *outLayers, int32_t *outFences) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        if (!outLayers || !outFences) {
            *outNum = static_cast<uint32_t>(s->release_layers_.size());
            return HWC2_ERROR_NONE;
        }
        uint32_t n = std::min<uint32_t>(*outNum, static_cast<uint32_t>(s->release_layers_.size()));
        for (uint32_t i = 0; i < n; ++i) {
            outLayers[i] = s->release_layers_[i].first;
            outFences[i] = s->release_layers_[i].second;
            s->release_layers_[i].second = -1;
        }
        for (uint32_t i = n; i < s->release_layers_.size(); ++i) {
            if (s->release_layers_[i].second >= 0) close(s->release_layers_[i].second);
        }
        s->release_layers_.clear();
        *outNum = n;
        return HWC2_ERROR_NONE;
    }

    // ---- Virtual display & no-op / layer setter boilerplate ----
    static int32_t FnCreateVirtualDisplay(hwc2_device_t *, uint32_t, uint32_t, int32_t *, hwc2_display_t *) {
        return HWC2_ERROR_NO_RESOURCES;
    }
    static int32_t FnDestroyVirtualDisplay(hwc2_device_t *, hwc2_display_t) { return HWC2_ERROR_BAD_DISPLAY; }
    static uint32_t FnGetMaxVirtualDisplayCount(hwc2_device_t *) { return 0; }
    static int32_t FnSetOutputBuffer(hwc2_device_t *, hwc2_display_t, buffer_handle_t, int32_t fence) {
        if (fence >= 0) close(fence);
        return HWC2_ERROR_BAD_DISPLAY;
    }
    static int32_t FnSetCursorPosition(hwc2_device_t *, hwc2_display_t d, hwc2_layer_t, int32_t, int32_t) {
        return (d == kPrimaryDisplay) ? HWC2_ERROR_NONE : HWC2_ERROR_BAD_DISPLAY;
    }

    template <typename Fn>
    static int32_t WithLayer(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, Fn &&fn) {
        if (dpy != kPrimaryDisplay) return HWC2_ERROR_BAD_DISPLAY;
        auto *s = Self(dev);
        std::lock_guard<std::mutex> lk(s->mtx_);
        auto it = s->layers_.find(id);
        if (it == s->layers_.end()) return HWC2_ERROR_BAD_LAYER;
        return fn(it->second.get());
    }

    static int32_t FnSetLayerBuffer(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id,
                                    buffer_handle_t buf, int32_t fence) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *L) {
            L->buffer = buf;
            if (L->acquire_fence >= 0 && L->acquire_fence != fence) {
                close(L->acquire_fence);
            }
            L->acquire_fence = fence;
            return HWC2_ERROR_NONE;
        });
    }
    static int32_t FnSetLayerCompositionType(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, int32_t t) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *L) { L->comp_type = t; return HWC2_ERROR_NONE; });
    }
    static int32_t FnSetLayerBlendMode(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, int32_t m) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *L) { L->blend_mode = m; return HWC2_ERROR_NONE; });
    }
    static int32_t FnSetLayerColor(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, hwc_color_t) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *) { return HWC2_ERROR_NONE; });
    }
    static int32_t FnSetLayerDataspace(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, int32_t ds) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *L) { L->dataspace = ds; return HWC2_ERROR_NONE; });
    }
    static int32_t FnSetLayerDisplayFrame(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, hwc_rect_t r) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *L) { L->display_frame = r; return HWC2_ERROR_NONE; });
    }
    static int32_t FnSetLayerPlaneAlpha(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, float a) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *L) { L->plane_alpha = a; return HWC2_ERROR_NONE; });
    }
    static int32_t FnSetLayerSidebandStream(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id,
                                            const native_handle_t *) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *) { return HWC2_ERROR_UNSUPPORTED; });
    }
    static int32_t FnSetLayerSourceCrop(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, hwc_frect_t r) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *L) { L->source_crop = r; return HWC2_ERROR_NONE; });
    }
    static int32_t FnSetLayerSurfaceDamage(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, hwc_region_t) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *) { return HWC2_ERROR_NONE; });
    }
    static int32_t FnSetLayerTransform(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, int32_t tr) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *L) { L->transform = tr; return HWC2_ERROR_NONE; });
    }
    static int32_t FnSetLayerVisibleRegion(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, hwc_region_t) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *) { return HWC2_ERROR_NONE; });
    }
    static int32_t FnSetLayerZOrder(hwc2_device_t *dev, hwc2_display_t dpy, hwc2_layer_t id, uint32_t z) {
        return WithLayer(dev, dpy, id, [&](HwcLayerState *L) { L->z_order = z; return HWC2_ERROR_NONE; });
    }

    static hwc2_function_pointer_t HookGetFunction(hwc2_device_t *, int32_t descriptor) {
        switch (descriptor) {
            case HWC2_FUNCTION_ACCEPT_DISPLAY_CHANGES: return reinterpret_cast<hwc2_function_pointer_t>(FnAcceptDisplayChanges);
            case HWC2_FUNCTION_CREATE_LAYER: return reinterpret_cast<hwc2_function_pointer_t>(FnCreateLayer);
            case HWC2_FUNCTION_CREATE_VIRTUAL_DISPLAY: return reinterpret_cast<hwc2_function_pointer_t>(FnCreateVirtualDisplay);
            case HWC2_FUNCTION_DESTROY_LAYER: return reinterpret_cast<hwc2_function_pointer_t>(FnDestroyLayer);
            case HWC2_FUNCTION_DESTROY_VIRTUAL_DISPLAY: return reinterpret_cast<hwc2_function_pointer_t>(FnDestroyVirtualDisplay);
            case HWC2_FUNCTION_DUMP: return reinterpret_cast<hwc2_function_pointer_t>(FnDump);
            case HWC2_FUNCTION_GET_ACTIVE_CONFIG: return reinterpret_cast<hwc2_function_pointer_t>(FnGetActiveConfig);
            case HWC2_FUNCTION_GET_CHANGED_COMPOSITION_TYPES: return reinterpret_cast<hwc2_function_pointer_t>(FnGetChangedCompositionTypes);
            case HWC2_FUNCTION_GET_CLIENT_TARGET_SUPPORT: return reinterpret_cast<hwc2_function_pointer_t>(FnGetClientTargetSupport);
            case HWC2_FUNCTION_GET_COLOR_MODES: return reinterpret_cast<hwc2_function_pointer_t>(FnGetColorModes);
            case HWC2_FUNCTION_GET_DISPLAY_ATTRIBUTE: return reinterpret_cast<hwc2_function_pointer_t>(FnGetDisplayAttribute);
            case HWC2_FUNCTION_GET_DISPLAY_CONFIGS: return reinterpret_cast<hwc2_function_pointer_t>(FnGetDisplayConfigs);
            case HWC2_FUNCTION_GET_DISPLAY_NAME: return reinterpret_cast<hwc2_function_pointer_t>(FnGetDisplayName);
            case HWC2_FUNCTION_GET_DISPLAY_REQUESTS: return reinterpret_cast<hwc2_function_pointer_t>(FnGetDisplayRequests);
            case HWC2_FUNCTION_GET_DISPLAY_TYPE: return reinterpret_cast<hwc2_function_pointer_t>(FnGetDisplayType);
            case HWC2_FUNCTION_GET_DOZE_SUPPORT: return reinterpret_cast<hwc2_function_pointer_t>(FnGetDozeSupport);
            case HWC2_FUNCTION_GET_HDR_CAPABILITIES: return reinterpret_cast<hwc2_function_pointer_t>(FnGetHdrCapabilities);
            case HWC2_FUNCTION_GET_MAX_VIRTUAL_DISPLAY_COUNT: return reinterpret_cast<hwc2_function_pointer_t>(FnGetMaxVirtualDisplayCount);
            case HWC2_FUNCTION_GET_RELEASE_FENCES: return reinterpret_cast<hwc2_function_pointer_t>(FnGetReleaseFences);
            case HWC2_FUNCTION_PRESENT_DISPLAY: return reinterpret_cast<hwc2_function_pointer_t>(FnPresentDisplay);
            case HWC2_FUNCTION_REGISTER_CALLBACK: return reinterpret_cast<hwc2_function_pointer_t>(FnRegisterCallback);
            case HWC2_FUNCTION_SET_ACTIVE_CONFIG: return reinterpret_cast<hwc2_function_pointer_t>(FnSetActiveConfig);
            case HWC2_FUNCTION_SET_CLIENT_TARGET: return reinterpret_cast<hwc2_function_pointer_t>(FnSetClientTarget);
            case HWC2_FUNCTION_SET_COLOR_MODE: return reinterpret_cast<hwc2_function_pointer_t>(FnSetColorMode);
            case HWC2_FUNCTION_SET_COLOR_TRANSFORM: return reinterpret_cast<hwc2_function_pointer_t>(FnSetColorTransform);
            case HWC2_FUNCTION_SET_CURSOR_POSITION: return reinterpret_cast<hwc2_function_pointer_t>(FnSetCursorPosition);
            case HWC2_FUNCTION_SET_LAYER_BLEND_MODE: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerBlendMode);
            case HWC2_FUNCTION_SET_LAYER_BUFFER: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerBuffer);
            case HWC2_FUNCTION_SET_LAYER_COLOR: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerColor);
            case HWC2_FUNCTION_SET_LAYER_COMPOSITION_TYPE: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerCompositionType);
            case HWC2_FUNCTION_SET_LAYER_DATASPACE: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerDataspace);
            case HWC2_FUNCTION_SET_LAYER_DISPLAY_FRAME: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerDisplayFrame);
            case HWC2_FUNCTION_SET_LAYER_PLANE_ALPHA: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerPlaneAlpha);
            case HWC2_FUNCTION_SET_LAYER_SIDEBAND_STREAM: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerSidebandStream);
            case HWC2_FUNCTION_SET_LAYER_SOURCE_CROP: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerSourceCrop);
            case HWC2_FUNCTION_SET_LAYER_SURFACE_DAMAGE: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerSurfaceDamage);
            case HWC2_FUNCTION_SET_LAYER_TRANSFORM: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerTransform);
            case HWC2_FUNCTION_SET_LAYER_VISIBLE_REGION: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerVisibleRegion);
            case HWC2_FUNCTION_SET_LAYER_Z_ORDER: return reinterpret_cast<hwc2_function_pointer_t>(FnSetLayerZOrder);
            case HWC2_FUNCTION_SET_OUTPUT_BUFFER: return reinterpret_cast<hwc2_function_pointer_t>(FnSetOutputBuffer);
            case HWC2_FUNCTION_SET_POWER_MODE: return reinterpret_cast<hwc2_function_pointer_t>(FnSetPowerMode);
            case HWC2_FUNCTION_SET_VSYNC_ENABLED: return reinterpret_cast<hwc2_function_pointer_t>(FnSetVsyncEnabled);
            case HWC2_FUNCTION_VALIDATE_DISPLAY: return reinterpret_cast<hwc2_function_pointer_t>(FnValidateDisplay);
            default:
                return nullptr;
        }
    }

    const gralloc_module_t *gralloc_ = nullptr;
    bool gralloc_has_perform_ = false;
    int drm_fd_ = -1;
    uint32_t conn_id_ = 0;
    uint32_t crtc_id_ = 0;
    uint32_t primary_plane_id_ = 0;
    uint32_t mode_blob_id_ = 0;
    drmModeModeInfo mode_{};
    DrmPropMap conn_props_, crtc_props_;
    std::vector<DrmPlaneInfo> planes_;

    uint32_t width_ = 1080;
    uint32_t height_ = 2220;
    int32_t vsync_period_ns_ = 16666667;
    int32_t dpi_x_ = 409000;
    int32_t dpi_y_ = 409000;

    std::mutex mtx_;
    bool validated_ = false;
    bool crtc_active_ = false;
    bool color_transform_identity_ = true;
    int32_t power_mode_ = HWC2_POWER_MODE_ON;
    hwc2_layer_t next_layer_id_ = 1;
    std::map<hwc2_layer_t, std::unique_ptr<HwcLayerState>> layers_;
    std::vector<std::pair<hwc2_layer_t, int32_t>> changed_layers_;
    std::vector<std::pair<hwc2_layer_t, int>> release_layers_;
    std::vector<PlannedPlane> plan_;
    bool plan_has_client_ = false;
    bool last_logged_client_ = false;
    size_t last_logged_planes_ = 0;
    std::string last_dump_;
    std::vector<hwc2_layer_t> prev_device_layers_;
    std::unordered_set<uint32_t> active_fb_ids_;
    std::unordered_set<uint32_t> prev_fb_ids_;
    std::unordered_set<uint32_t> prev_enabled_plane_ids_;
    uint32_t last_power_fb_id_ = 0;

    buffer_handle_t client_target_ = nullptr;
    int client_acquire_fence_ = -1;
    int last_present_fence_ = -1;
    std::list<CachedFb> fb_lru_;
    std::vector<CachedFb> untracked_fbs_;
    std::vector<CachedFb> prev_untracked_fbs_;
    std::unordered_map<uint32_t, int> gem_handle_refs_;

    HWC2_PFN_HOTPLUG hotplug_cb_ = nullptr;
    hwc2_callback_data_t hotplug_data_ = nullptr;
    HWC2_PFN_REFRESH refresh_cb_ = nullptr;
    hwc2_callback_data_t refresh_data_ = nullptr;

    std::mutex vsync_mtx_;
    std::condition_variable vsync_cv_;
    bool vsync_enabled_ = false;
    bool stop_vsync_ = false;
    HWC2_PFN_VSYNC vsync_cb_ = nullptr;
    hwc2_callback_data_t vsync_data_ = nullptr;
    std::thread vsync_thread_;
};

static int OpenHwcDevice(const struct hw_module_t *module, const char *name,
                         struct hw_device_t **device) {
    if (!name || strcmp(name, HWC_HARDWARE_COMPOSER) != 0) {
        return -EINVAL;
    }
    auto dev = std::make_unique<MsmHwcDevice>(module);
    if (!dev->Init()) {
        return -ENODEV;
    }
    *device = &dev.release()->common;
    return 0;
}

static struct hw_module_methods_t hwc_module_methods = {
    .open = OpenHwcDevice,
};

} // namespace

struct hw_module_t HAL_MODULE_INFO_SYM = {
    .tag = HARDWARE_MODULE_TAG,
    .module_api_version = HWC_MODULE_API_VERSION_0_1,
    .hal_api_version = 0,
    .id = HWC_HARDWARE_MODULE_ID,
    .name = "MSM Multi-Plane Atomic DRM HWC2",
    .author = "a9y18qlte",
    .methods = &hwc_module_methods,
    .dso = nullptr,
    .reserved = {},
};
