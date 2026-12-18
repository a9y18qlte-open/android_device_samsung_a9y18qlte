/*
 * SPDX-FileCopyrightText: 2016 The Android Open Source Project
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <hidl/HidlSupport.h>

#include <functional>

#include "async_fd_watcher.h"
#include "h4_protocol.h"

namespace aidl::android::hardware::bluetooth::impl {

namespace async = ::android::hardware::bluetooth::async;
namespace hci = ::android::hardware::bluetooth::hci;

using ::android::hardware::hidl_vec;
using InitializeCompleteCallback = std::function<void(bool success)>;
using PacketReadCallback = std::function<void(const hidl_vec<uint8_t>&)>;

class VendorInterface {
  public:
    static bool Initialize(InitializeCompleteCallback initialize_complete_cb,
                           PacketReadCallback event_cb, PacketReadCallback acl_cb,
                           PacketReadCallback sco_cb, PacketReadCallback iso_cb);
    static void Shutdown();
    static VendorInterface* get();

    size_t Send(uint8_t type, const uint8_t* data, size_t length);

  private:
    virtual ~VendorInterface() = default;

    bool Open(InitializeCompleteCallback initialize_complete_cb, PacketReadCallback event_cb,
              PacketReadCallback acl_cb, PacketReadCallback sco_cb, PacketReadCallback iso_cb);
    void Close();

    int OpenRfkill();
    void SetRfkillBlocked(bool blocked);
    void OnDataReady(int fd);

    int hci_fd_{-1};
    int rfkill_fd_{-1};
    uint32_t rfkill_idx_{0};
    async::AsyncFdWatcher fd_watcher_;
    hci::H4Protocol* hci_{nullptr};
    PacketReadCallback event_cb_;
    PacketReadCallback acl_cb_;
    PacketReadCallback sco_cb_;
    PacketReadCallback iso_cb_;
};

}  // namespace aidl::android::hardware::bluetooth::impl
