/*
 * Copyright (C) 2027 The Android Open Source Project
 * SPDX-License-Identifier: Apache-2.0
 *
 * Private system_ext Binder broker for the Trogdor USB installer.
 *
 * This first broker revision is deliberately fail-closed: the worker and
 * durable operation journal are not integrated yet, so StartInstall must not
 * start the legacy property-triggered disk writer.
 */
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/binder_status.h>

#include <aidl/com/yajatkumar/androidinstaller/ipc/BnInstallerService.h>
#include <aidl/com/yajatkumar/androidinstaller/ipc/InstallerLogChunk.h>
#include <aidl/com/yajatkumar/androidinstaller/ipc/InstallerStatus.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using aidl::com::yajatkumar::androidinstaller::ipc::BnInstallerService;
using aidl::com::yajatkumar::androidinstaller::ipc::InstallerLogChunk;
using aidl::com::yajatkumar::androidinstaller::ipc::InstallerStatus;

namespace {
constexpr char kServiceName[] =
        "com.yajatkumar.androidinstaller.ipc.IInstallerService/default";
constexpr int32_t kMaxLogBytes = 64 * 1024;

class InstallerService final : public BnInstallerService {
public:
    ndk::ScopedAStatus startInstall(const std::string& targetDisk,
                                    std::string* outOperationId) override {
        (void)targetDisk;
        if (outOperationId != nullptr) {
            outOperationId->clear();
        }
        // Do not fall back to vendor.installer.* properties or launch the
        // legacy init service. A dedicated worker must be integrated first.
        return ndk::ScopedAStatus::fromExceptionCode(
                EX_UNSUPPORTED_OPERATION,
                "Installer worker is not integrated; no disk operation was started");
    }

    ndk::ScopedAStatus getCurrentStatus(InstallerStatus* out) override {
        if (out == nullptr) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        *out = unavailableStatus("");
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getStatus(const std::string& operationId,
                                 InstallerStatus* out) override {
        if (out == nullptr) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        *out = unavailableStatus(operationId);
        out->state = "unknown";
        out->message = "No durable installer operation journal is available";
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus readLog(const std::string& operationId, int64_t offset,
                               int32_t maxBytes, InstallerLogChunk* out) override {
        (void)operationId;
        if (out == nullptr || offset < 0 || maxBytes < 0) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        // The broker has no /metadata access in this stage. Return an empty,
        // terminal chunk rather than exposing the legacy log file.
        const int32_t bounded = maxBytes > kMaxLogBytes ? kMaxLogBytes : maxBytes;
        (void)bounded;
        out->data.clear();
        out->nextOffset = offset;
        out->eof = true;
        return ndk::ScopedAStatus::ok();
    }

private:
    static InstallerStatus unavailableStatus(const std::string& operationId) {
        InstallerStatus status;
        status.operationId = operationId;
        status.state = "unavailable";
        status.percent = 0;
        status.message = "Installer worker integration is pending; no disk operation can run";
        status.exitCode = -1;
        status.workerAlive = false;
        status.logOffset = 0;
        return status;
    }
};
}  // namespace

int main() {
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    auto service = ndk::SharedRefBase::make<InstallerService>();
    const binder_status_t status =
            AServiceManager_addService(service->asBinder().get(), kServiceName);
    if (status != STATUS_OK) {
        return 1;
    }
    ABinderProcess_joinThreadPool();
    return 0;
}
