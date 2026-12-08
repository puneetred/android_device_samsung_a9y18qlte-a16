#pragma once
#include <android/hidl/base/1.0/types.h>
#include <hidl/HidlSupport.h>
#include <hidl/Status.h>
#include <functional>

namespace android { namespace hidl { namespace base { namespace V1_0 {
struct IBase : virtual public ::android::RefBase {
    typedef IBase Pure;
    typedef ::android::hardware::details::i_tag _hidl_tag;

    virtual bool isRemote() const { return false; }
    virtual ::android::hardware::Return<void> interfaceChain(std::function<void(const ::android::hardware::hidl_vec<::android::hardware::hidl_string>&)> _hidl_cb) = 0;
    virtual ::android::hardware::Return<void> debug(const ::android::hardware::hidl_handle& fd, const ::android::hardware::hidl_vec<::android::hardware::hidl_string>& options) = 0;
    virtual ::android::hardware::Return<void> interfaceDescriptor(std::function<void(const ::android::hardware::hidl_string&)> _hidl_cb) = 0;
    virtual ::android::hardware::Return<void> getHashChain(std::function<void(const ::android::hardware::hidl_vec<::android::hardware::hidl_array<uint8_t, 32>>&)> _hidl_cb) = 0;
    virtual ::android::hardware::Return<void> setHALInstrumentation() = 0;
    virtual ::android::hardware::Return<bool> linkToDeath(const ::android::sp<::android::hardware::hidl_death_recipient>& recipient, uint64_t cookie) = 0;
    virtual ::android::hardware::Return<void> ping() = 0;
    virtual ::android::hardware::Return<void> getDebugInfo(std::function<void(const DebugInfo&)> _hidl_cb) = 0;
    virtual ::android::hardware::Return<void> notifySyspropsChanged() = 0;
    virtual ::android::hardware::Return<bool> unlinkToDeath(const ::android::sp<::android::hardware::hidl_death_recipient>& recipient) = 0;
    virtual ~IBase() = default;

    static const char* descriptor;
};
}}}}
