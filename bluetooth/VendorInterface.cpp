/*
 * SPDX-FileCopyrightText: 2016 The Android Open Source Project
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "android.hardware.bluetooth-service.a9y18qlte"

#include "VendorInterface.h"
#include "BluetoothAddress.h"

#include <android-base/logging.h>
#include <log/log.h>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr int kBtProtoHci = 1;
constexpr uint16_t kHciChannelUser = 1;

constexpr uint8_t kRfkillTypeBluetooth = 2;
constexpr uint8_t kRfkillOpChange = 2;

struct SockAddrHci {
    uint16_t hci_family;
    uint16_t hci_dev;
    uint16_t hci_channel;
};

struct RfkillEvent {
    uint32_t idx;
    uint8_t type;
    uint8_t op;
    uint8_t soft;
    uint8_t hard;
} __attribute__((packed));

aidl::android::hardware::bluetooth::impl::VendorInterface* g_vendor_interface = nullptr;

}  // namespace

namespace aidl::android::hardware::bluetooth::impl {

bool VendorInterface::Initialize(InitializeCompleteCallback initialize_complete_cb,
                                 PacketReadCallback event_cb, PacketReadCallback acl_cb,
                                 PacketReadCallback sco_cb, PacketReadCallback iso_cb) {
    LOG_ALWAYS_FATAL_IF(g_vendor_interface != nullptr, "%s called twice!", __func__);
    g_vendor_interface = new VendorInterface();
    if (!g_vendor_interface->Open(std::move(initialize_complete_cb), std::move(event_cb),
                                  std::move(acl_cb), std::move(sco_cb), std::move(iso_cb))) {
        delete g_vendor_interface;
        g_vendor_interface = nullptr;
        return false;
    }
    return true;
}

void VendorInterface::Shutdown() {
    LOG_ALWAYS_FATAL_IF(g_vendor_interface == nullptr, "%s called before Initialize!", __func__);
    g_vendor_interface->Close();
    delete g_vendor_interface;
    g_vendor_interface = nullptr;
}

VendorInterface* VendorInterface::get() {
    return g_vendor_interface;
}

int VendorInterface::OpenRfkill() {
    int fd = open("/dev/rfkill", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        LOG(WARNING) << __func__ << ": unable to open /dev/rfkill: " << strerror(errno);
        return -1;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }

    RfkillEvent event{};
    while (read(fd, &event, sizeof(event)) == sizeof(event)) {
        if (event.type == kRfkillTypeBluetooth) {
            rfkill_idx_ = event.idx;
            rfkill_fd_ = fd;
            return fd;
        }
    }

    close(fd);
    return -1;
}

void VendorInterface::SetRfkillBlocked(bool blocked) {
    if (rfkill_fd_ < 0) return;

    RfkillEvent event = {
        .idx = rfkill_idx_,
        .type = kRfkillTypeBluetooth,
        .op = kRfkillOpChange,
        .soft = static_cast<uint8_t>(blocked ? 1 : 0),
        .hard = 0,
    };
    if (write(rfkill_fd_, &event, sizeof(event)) < 0) {
        LOG(WARNING) << __func__ << ": rfkill write failed: " << strerror(errno);
    }
}

bool VendorInterface::Open(InitializeCompleteCallback initialize_complete_cb,
                           PacketReadCallback event_cb, PacketReadCallback acl_cb,
                           PacketReadCallback sco_cb, PacketReadCallback iso_cb) {
    OpenRfkill();
    SetRfkillBlocked(false);

    for (int attempt = 0; attempt < 20; ++attempt) {
        int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, kBtProtoHci);
        if (fd < 0) {
            LOG(ERROR) << __func__ << ": socket(AF_BLUETOOTH) failed: " << strerror(errno);
            SetRfkillBlocked(true);
            if (rfkill_fd_ >= 0) {
                close(rfkill_fd_);
                rfkill_fd_ = -1;
            }
            return false;
        }

        SockAddrHci addr{AF_BLUETOOTH, 0, kHciChannelUser};
        if (bind(fd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) == 0) {
            hci_fd_ = fd;
            break;
        }

        int err = errno;
        close(fd);
        if (err != ENODEV && err != EBUSY) {
            LOG(ERROR) << __func__ << ": bind(HCI_CHANNEL_USER) failed: " << strerror(err);
            SetRfkillBlocked(true);
            if (rfkill_fd_ >= 0) {
                close(rfkill_fd_);
                rfkill_fd_ = -1;
            }
            return false;
        }
        usleep(250000);
    }

    if (hci_fd_ < 0) {
        LOG(ERROR) << __func__ << ": timed out waiting for hci0";
        SetRfkillBlocked(true);
        if (rfkill_fd_ >= 0) {
            close(rfkill_fd_);
            rfkill_fd_ = -1;
        }
        return false;
    }

    uint8_t local_bda[BluetoothAddress::kBytes]{};
    if (BluetoothAddress::get_local_address(local_bda)) {
        // QCA EDL_WRITE_BD_ADDR_OPCODE (0xFC14), big-endian 6-byte address.
        const uint8_t cmd[10] = {
            0x01,      0x14,         0xfc,         0x06,         local_bda[0],
            local_bda[1], local_bda[2], local_bda[3], local_bda[4], local_bda[5],
        };
        if (write(hci_fd_, cmd, sizeof(cmd)) == sizeof(cmd)) {
            struct pollfd pfd = {.fd = hci_fd_, .events = POLLIN, .revents = 0};
            if (poll(&pfd, 1, 2000) > 0 && (pfd.revents & POLLIN)) {
                uint8_t evt[64];
                ssize_t n = read(hci_fd_, evt, sizeof(evt));
                if (n >= 7) {
                    LOG(INFO) << __func__ << ": programmed factory BD_ADDR (status="
                              << static_cast<int>(evt[6]) << ")";
                }
            }
        } else {
            LOG(WARNING) << __func__ << ": failed to write BD_ADDR: " << strerror(errno);
        }
    } else {
        LOG(WARNING) << __func__ << ": no factory BD_ADDR found, using controller default";
    }

    event_cb_ = event_cb;
    acl_cb_ = acl_cb;
    sco_cb_ = sco_cb;
    iso_cb_ = iso_cb;
    hci_ = new hci::H4Protocol(hci_fd_, std::move(event_cb), std::move(acl_cb),
                             std::move(sco_cb), std::move(iso_cb));

    fd_watcher_.WatchFdForNonBlockingReads(hci_fd_, [this](int fd) { OnDataReady(fd); });

    initialize_complete_cb(true);
    return true;
}

void VendorInterface::OnDataReady(int fd) {
    uint8_t buf[4096];
    ssize_t n = TEMP_FAILURE_RETRY(read(fd, buf, sizeof(buf)));
    if (n < 0) {
        if (errno != EAGAIN) LOG(ERROR) << __func__ << ": read failed: " << strerror(errno);
        return;
    }
    if (n < 2) return;

    hidl_vec<uint8_t> packet;
    packet.resize(n - 1);
    memcpy(packet.data(), buf + 1, n - 1);

    switch (buf[0]) {
        case 0x02:
            if (acl_cb_) acl_cb_(packet);
            break;
        case 0x03:
            if (sco_cb_) sco_cb_(packet);
            break;
        case 0x04:
            if (event_cb_) event_cb_(packet);
            break;
        case 0x05:
            if (iso_cb_) iso_cb_(packet);
            break;
        default:
            LOG(WARNING) << __func__ << ": unknown packet type " << static_cast<int>(buf[0]);
            break;
    }
}

void VendorInterface::Close() {
    fd_watcher_.StopWatchingFileDescriptors();

    if (hci_ != nullptr) {
        delete hci_;
        hci_ = nullptr;
    }

    if (hci_fd_ >= 0) {
        close(hci_fd_);
        hci_fd_ = -1;
    }

    SetRfkillBlocked(true);
    if (rfkill_fd_ >= 0) {
        close(rfkill_fd_);
        rfkill_fd_ = -1;
    }
}

size_t VendorInterface::Send(uint8_t type, const uint8_t* data, size_t length) {
    if (hci_ == nullptr) {
        LOG(ERROR) << __func__ << ": interface not open";
        return 0;
    }
    return hci_->Send(type, data, length);
}

}  // namespace aidl::android::hardware::bluetooth::impl
