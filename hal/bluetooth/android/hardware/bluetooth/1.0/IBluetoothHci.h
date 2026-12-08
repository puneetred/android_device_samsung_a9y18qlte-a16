#pragma once
#include <android/hidl/base/1.0/IBase.h>
#include <android/hardware/bluetooth/1.0/IBluetoothHciCallbacks.h>
#include <android/hardware/bluetooth/1.0/types.h>
namespace android { namespace hardware { namespace bluetooth { namespace V1_0 {
struct IBluetoothHci : public ::android::hidl::base::V1_0::IBase {
    typedef ::android::hardware::details::i_tag _hidl_tag;
    typedef IBluetoothHci Pure;

    virtual bool isRemote() const override { return false; }
    ::android::hardware::Return<void> interfaceChain(std::function<void(const ::android::hardware::hidl_vec<::android::hardware::hidl_string>&)> _hidl_cb) override;
    ::android::hardware::Return<void> debug(const ::android::hardware::hidl_handle& fd, const ::android::hardware::hidl_vec<::android::hardware::hidl_string>& options) override;
    ::android::hardware::Return<void> interfaceDescriptor(std::function<void(const ::android::hardware::hidl_string&)> _hidl_cb) override;
    ::android::hardware::Return<void> getHashChain(std::function<void(const ::android::hardware::hidl_vec<::android::hardware::hidl_array<uint8_t, 32>>&)> _hidl_cb) override;
    ::android::hardware::Return<void> setHALInstrumentation() override;
    ::android::hardware::Return<bool> linkToDeath(const ::android::sp<::android::hardware::hidl_death_recipient>& recipient, uint64_t cookie) override;
    ::android::hardware::Return<void> ping() override;
    ::android::hardware::Return<void> getDebugInfo(std::function<void(const ::android::hidl::base::V1_0::DebugInfo&)> _hidl_cb) override;
    ::android::hardware::Return<void> notifySyspropsChanged() override;
    ::android::hardware::Return<bool> unlinkToDeath(const ::android::sp<::android::hardware::hidl_death_recipient>& recipient) override;
    virtual ~IBluetoothHci() = default;

    virtual ::android::hardware::Return<void> initialize(const ::android::sp<IBluetoothHciCallbacks>& callback) = 0;
    virtual ::android::hardware::Return<void> sendHciCommand(const HciPacket& command) = 0;
    virtual ::android::hardware::Return<void> sendAclData(const HciPacket& data) = 0;
    virtual ::android::hardware::Return<void> sendScoData(const HciPacket& data) = 0;
    virtual ::android::hardware::Return<void> close() = 0;

    ::android::status_t registerAsService(const std::string& serviceName = "default");
    static const char* descriptor;
};
}}}}
