#define LOG_TAG "bt_hci_kernel"
#include <log/log.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <android/hardware/bluetooth/1.0/IBluetoothHci.h>
namespace android { namespace hardware {
void configureRpcThreadpool(size_t maxThreads, bool callerWillJoin);
void joinRpcThreadpool();
}}

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif
#ifndef HCI_CHANNEL_USER
#define HCI_CHANNEL_USER 1
#endif
#ifndef HCIDEVDOWN
#define HCIDEVDOWN _IOW('H', 202, int)
#endif

#define HCI_COMMAND_PKT 0x01
#define HCI_ACLDATA_PKT 0x02
#define HCI_SCODATA_PKT 0x03
#define HCI_EVENT_PKT   0x04

struct sockaddr_hci {
    sa_family_t    hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

using ::android::sp;
using ::android::wp;
using ::android::hardware::Return;
using ::android::hardware::Void;
using ::android::hardware::hidl_death_recipient;
using ::android::hardware::hidl_vec;
using ::android::hardware::bluetooth::V1_0::HciPacket;
using ::android::hardware::bluetooth::V1_0::IBluetoothHci;
using ::android::hardware::bluetooth::V1_0::IBluetoothHciCallbacks;
using ::android::hardware::bluetooth::V1_0::Status;
using ::android::hidl::base::V1_0::IBase;

namespace {

static void EnsureBtUnblocked() {
    DIR *d = opendir("/sys/class/rfkill");
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        char tpath[128], spath[128], buf[32]{};
        snprintf(tpath, sizeof(tpath), "/sys/class/rfkill/%s/type", de->d_name);
        int fd = open(tpath, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            ::close(fd);
            if (n > 0 && strncmp(buf, "bluetooth", 9) == 0) {
                snprintf(spath, sizeof(spath), "/sys/class/rfkill/%s/state", de->d_name);
                int sfd = open(spath, O_WRONLY | O_CLOEXEC);
                if (sfd >= 0) {
                    const char one = '1';
                    write(sfd, &one, 1);
                    ::close(sfd);
                }
            }
        }
    }
    closedir(d);
}

class KernelBluetoothHci : public IBluetoothHci {
  public:
    KernelBluetoothHci() = default;
    ~KernelBluetoothHci() override { CloseInternal(); }

    Return<void> initialize(const sp<IBluetoothHciCallbacks>& cb) override {
        ALOGI("KernelBluetoothHci::initialize() called");
        if (!cb) return Void();

        CloseInternal();
        EnsureBtUnblocked();

        // Take hci0 down cleanly first in case it is UP in kernel raw mode
        int ctl = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
        if (ctl >= 0) {
            if (ioctl(ctl, HCIDEVDOWN, 0) != 0 && errno != EALREADY) {
                ALOGW("HCIDEVDOWN(0): %s", strerror(errno));
            }
            ::close(ctl);
        }

        int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
        if (fd < 0) {
            ALOGE("socket(AF_BLUETOOTH, BTPROTO_HCI) failed: %s", strerror(errno));
            cb->initializationComplete(Status::INITIALIZATION_ERROR);
            return Void();
        }

        struct sockaddr_hci addr {};
        addr.hci_family = AF_BLUETOOTH;
        addr.hci_dev = 0;
        addr.hci_channel = HCI_CHANNEL_USER;
        if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
            ALOGE("bind(hci0, HCI_CHANNEL_USER) failed: %s", strerror(errno));
            ::close(fd);
            cb->initializationComplete(Status::INITIALIZATION_ERROR);
            return Void();
        }

        int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (efd < 0) {
            ::close(fd);
            cb->initializationComplete(Status::INITIALIZATION_ERROR);
            return Void();
        }

        {
            std::lock_guard<std::mutex> lk(mtx_);
            hci_fd_ = fd;
            stop_efd_ = efd;
            cb_ = cb;
            running_ = true;
            death_ = new ClientDeath(this);
            cb->linkToDeath(death_, 0);
            rx_thread_ = std::thread(&KernelBluetoothHci::RxLoop, this);
        }

        ALOGI("Bound hci0 via HCI_CHANNEL_USER cleanly (fd=%d)", fd);
        cb->initializationComplete(Status::SUCCESS);
        return Void();
    }

    Return<void> sendHciCommand(const HciPacket& command) override {
        SendPacket(HCI_COMMAND_PKT, command);
        return Void();
    }
    Return<void> sendAclData(const HciPacket& data) override {
        SendPacket(HCI_ACLDATA_PKT, data);
        return Void();
    }
    Return<void> sendScoData(const HciPacket& data) override {
        SendPacket(HCI_SCODATA_PKT, data);
        return Void();
    }

    Return<void> close() override {
        ALOGI("KernelBluetoothHci::close()");
        CloseInternal();
        return Void();
    }

  private:
    struct ClientDeath : public hidl_death_recipient {
        wp<KernelBluetoothHci> parent;
        explicit ClientDeath(KernelBluetoothHci *p) : parent(p) {}
        void serviceDied(uint64_t, const wp<IBase>&) override {
            sp<KernelBluetoothHci> p = parent.promote();
            if (p) p->CloseInternal();
        }
    };

    void SendPacket(uint8_t type, const HciPacket& pkt) {
        std::lock_guard<std::mutex> lk(write_mtx_);
        int fd = hci_fd_.load();
        if (fd < 0 || pkt.size() == 0) return;

        struct iovec iov[2];
        iov[0].iov_base = &type;
        iov[0].iov_len = 1;
        iov[1].iov_base = const_cast<uint8_t *>(pkt.data());
        iov[1].iov_len = pkt.size();
        ssize_t ret = writev(fd, iov, 2);
        if (ret < 0) {
            ALOGE("HCI writev(type=0x%02x, len=%zu) failed: %s", type, pkt.size(), strerror(errno));
        }
    }

    void CloseInternal() {
        std::thread th;
        int efd = -1;
        int fd = -1;
        sp<IBluetoothHciCallbacks> cb;
        sp<ClientDeath> death;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            running_ = false;
            efd = stop_efd_;
            stop_efd_ = -1;
            fd = hci_fd_.exchange(-1);
            cb = cb_;
            cb_ = nullptr;
            death = death_;
            death_ = nullptr;
            if (efd >= 0) {
                uint64_t one = 1;
                write(efd, &one, sizeof(one));
            }
            if (rx_thread_.joinable()) {
                th = std::move(rx_thread_);
            }
        }
        if (cb && death) cb->unlinkToDeath(death);
        if (th.joinable() && th.get_id() != std::this_thread::get_id()) th.join();
        if (fd >= 0) ::close(fd);
        if (efd >= 0) ::close(efd);
    }

    void RxLoop() {
        uint8_t buf[4096];
        while (running_) {
            int fd = hci_fd_.load();
            int efd = stop_efd_;
            if (fd < 0 || efd < 0) break;

            struct pollfd pfds[2] = {
                { fd, POLLIN, 0 },
                { efd, POLLIN, 0 },
            };
            int ret = poll(pfds, 2, -1);
            if (ret < 0) {
                if (errno == EINTR) continue;
                ALOGE("HCI poll failed: %s", strerror(errno));
                break;
            }
            if (pfds[1].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) break;
            if (pfds[0].revents & POLLIN) {
                ssize_t n = read(fd, buf, sizeof(buf));
                if (n < 0) {
                    if (errno == EINTR || errno == EAGAIN) continue;
                    ALOGE("HCI read failed: %s", strerror(errno));
                    break;
                }
                if (n <= 1) continue;
                sp<IBluetoothHciCallbacks> cb;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    cb = cb_;
                }
                if (!cb) break;
                hidl_vec<uint8_t> pkt;
                pkt.setToExternal(buf + 1, static_cast<size_t>(n - 1));
                switch (buf[0]) {
                    case HCI_EVENT_PKT: cb->hciEventReceived(pkt); break;
                    case HCI_ACLDATA_PKT: cb->aclDataReceived(pkt); break;
                    case HCI_SCODATA_PKT: cb->scoDataReceived(pkt); break;
                    default: break;
                }
            } else if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                ALOGW("HCI socket hangup/err revents=0x%x", pfds[0].revents);
                break;
            }
        }
    }

    std::mutex mtx_;
    std::mutex write_mtx_;
    std::atomic<int> hci_fd_{-1};
    int stop_efd_ = -1;
    std::atomic<bool> running_{false};
    sp<IBluetoothHciCallbacks> cb_;
    sp<ClientDeath> death_;
    std::thread rx_thread_;
};

} // namespace

int main() {
    ::android::hardware::configureRpcThreadpool(1, true);
    sp<IBluetoothHci> hci = new KernelBluetoothHci();
    auto status = hci->registerAsService("default");
    if (status != ::android::OK) {
        ALOGE("Failed to register IBluetoothHci@1.0/default: %d", status);
        return 1;
    }
    ALOGI("Registered android.hardware.bluetooth@1.0::IBluetoothHci/default over kernel hci0");
    ::android::hardware::joinRpcThreadpool();
    return 0;
}
