#pragma once
#include <stdint.h>
#include <hidl/HidlSupport.h>
namespace android { namespace hardware { namespace bluetooth { namespace V1_0 {
enum class Status : uint32_t {
    SUCCESS = 0,
    TRANSPORT_ERROR = 1,
    INITIALIZATION_ERROR = 2,
    UNKNOWN = 3,
};
typedef ::android::hardware::hidl_vec<uint8_t> HciPacket;
}}}}
