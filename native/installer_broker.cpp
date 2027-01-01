/*
 * Copyright (C) 2027 Trogdor Android Installer contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Private system_ext Binder broker for the Trogdor USB installer.
 *
 * The broker owns a small, durable operation journal and can query the
 * unprivileged init-managed worker over a bounded local socket protocol.
 * Installation remains fail-closed until a privileged worker protocol has
 * been reviewed and implemented.
 */
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/binder_status.h>
#include <cutils/sockets.h>

#include <aidl/com/yajatkumar/androidinstaller/ipc/BnInstallerService.h>
#include <aidl/com/yajatkumar/androidinstaller/ipc/InstallerLogChunk.h>
#include <aidl/com/yajatkumar/androidinstaller/ipc/InstallerStatus.h>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

using aidl::com::yajatkumar::androidinstaller::ipc::BnInstallerService;
using aidl::com::yajatkumar::androidinstaller::ipc::InstallerLogChunk;
using aidl::com::yajatkumar::androidinstaller::ipc::InstallerStatus;

namespace {
constexpr char kServiceName[] =
        "com.yajatkumar.androidinstaller.ipc.IInstallerService/default";
constexpr char kJournalDirectory[] = "/metadata/installer_broker";
constexpr char kJournalName[] = "journal";
constexpr uid_t kSystemUid = 1000;
constexpr size_t kMaxJournalBytes = 4096;
constexpr size_t kMaxWorkerReplyBytes = 64;
constexpr int kWorkerTimeoutSeconds = 2;

struct Journal {
    std::string state = "idle";
    std::string operationId;
    std::string target;
    int percent = 0;
    int exitCode = -1;
    pid_t workerPid = 0;
    uint64_t workerStartTime = 0;
    int64_t logOffset = 0;
    bool valid = true;
    std::string error;
};

bool WriteAll(int fd, const char* data, size_t size) {
    size_t offset = 0;
    while (offset < size) {
        const ssize_t count = write(fd, data + offset, size - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<size_t>(count);
    }
    return true;
}

bool ReadBounded(int fd, std::string* out, size_t limit) {
    if (out == nullptr) return false;
    out->clear();
    char buffer[512];
    while (out->size() <= limit) {
        const ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return false;
        if (count == 0) return true;
        if (out->size() + static_cast<size_t>(count) > limit) return false;
        out->append(buffer, static_cast<size_t>(count));
    }
    return false;
}

bool ParseInt64(const std::string& value, int64_t* out) {
    if (out == nullptr || value.empty()) return false;
    char* end = nullptr;
    errno = 0;
    const long long parsed = strtoll(value.c_str(), &end, 10);
    if (errno != 0 || end == value.c_str() || *end != '\0') return false;
    *out = static_cast<int64_t>(parsed);
    return true;
}

bool ParseUint64(const std::string& value, uint64_t* out) {
    if (out == nullptr || value.empty() || value[0] == '-') return false;
    char* end = nullptr;
    errno = 0;
    const unsigned long long parsed = strtoull(value.c_str(), &end, 10);
    if (errno != 0 || end == value.c_str() || *end != '\0') return false;
    *out = static_cast<uint64_t>(parsed);
    return true;
}

bool IsSafeToken(const std::string& value, size_t maxLength) {
    if (value.size() > maxLength) return false;
    for (const unsigned char c : value) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
              c == '/')) {
            return false;
        }
    }
    return true;
}

std::string SerializeJournal(const Journal& journal) {
    std::ostringstream out;
    out << "version=1\n"
        << "state=" << journal.state << "\n"
        << "operation_id=" << journal.operationId << "\n"
        << "target=" << journal.target << "\n"
        << "worker_pid=" << journal.workerPid << "\n"
        << "worker_starttime=" << journal.workerStartTime << "\n"
        << "percent=" << journal.percent << "\n"
        << "exit_code=" << journal.exitCode << "\n"
        << "log_offset=" << journal.logOffset << "\n";
    return out.str();
}

bool ParseJournal(const std::string& text, Journal* journal) {
    if (journal == nullptr || text.empty() || text.size() > kMaxJournalBytes) {
        return false;
    }

    std::map<std::string, std::string> fields;
    std::istringstream input(text);
    std::string line;
    while (std::getline(input, line)) {
        if (line.empty()) continue;
        const size_t separator = line.find('=');
        if (separator == std::string::npos || separator == 0 ||
            !fields.emplace(line.substr(0, separator),
                            line.substr(separator + 1)).second) {
            return false;
        }
    }

    static const char* const required[] = {
            "version", "state", "operation_id", "target", "worker_pid",
            "worker_starttime", "percent", "exit_code", "log_offset"};
    if (fields.size() != sizeof(required) / sizeof(required[0])) return false;
    for (const char* key : required) {
        if (fields.find(key) == fields.end()) return false;
    }

    int64_t version = 0, pid = 0, percent = 0, exitCode = 0, logOffset = 0;
    uint64_t startTime = 0;
    if (!ParseInt64(fields["version"], &version) || version != 1 ||
        !ParseInt64(fields["worker_pid"], &pid) || pid < 0 || pid > INT32_MAX ||
        !ParseUint64(fields["worker_starttime"], &startTime) ||
        !ParseInt64(fields["percent"], &percent) || percent < 0 || percent > 100 ||
        !ParseInt64(fields["exit_code"], &exitCode) ||
        exitCode < INT32_MIN || exitCode > INT32_MAX ||
        !ParseInt64(fields["log_offset"], &logOffset) || logOffset < 0) {
        return false;
    }

    const std::string& state = fields["state"];
    if (state != "idle" && state != "starting" && state != "running" &&
        state != "succeeded" && state != "failed" && state != "unknown") {
        return false;
    }
    if (!IsSafeToken(fields["operation_id"], 64) ||
        !IsSafeToken(fields["target"], 160) ||
        ((pid == 0) != (startTime == 0))) {
        return false;
    }
    if (state == "idle" &&
        (!fields["operation_id"].empty() || !fields["target"].empty() || pid != 0)) {
        return false;
    }
    if ((state == "starting" || state == "running") &&
        (fields["operation_id"].empty() || pid <= 0 || startTime == 0)) {
        return false;
    }
    if ((state == "succeeded" || state == "failed") &&
        fields["operation_id"].empty()) {
        return false;
    }

    journal->state = state;
    journal->operationId = fields["operation_id"];
    journal->target = fields["target"];
    journal->workerPid = static_cast<pid_t>(pid);
    journal->workerStartTime = startTime;
    journal->percent = static_cast<int>(percent);
    journal->exitCode = static_cast<int>(exitCode);
    journal->logOffset = logOffset;
    journal->valid = true;
    journal->error.clear();
    return true;
}

bool ReadProcessStartTime(pid_t pid, uint64_t* startTime) {
    if (pid <= 0 || startTime == nullptr) return false;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;

    std::string content;
    const bool readOk = ReadBounded(fd, &content, 4096);
    close(fd);
    if (!readOk || content.empty()) return false;

    // comm (field 2) may contain spaces and parentheses. The final ')' marks
    // its end; the first token after it is state (field 3).
    const size_t closeParen = content.rfind(')');
    if (closeParen == std::string::npos || closeParen + 1 >= content.size()) {
        return false;
    }
    std::istringstream fields(content.substr(closeParen + 1));
    std::string token;
    for (int field = 3; field <= 22; ++field) {
        if (!(fields >> token)) return false;
        if (field == 22) return ParseUint64(token, startTime);
    }
    return false;
}

bool ProbeWorker(std::string* detail) {
    const int fd = socket_local_client("installer_worker",
                                       ANDROID_SOCKET_NAMESPACE_RESERVED,
                                       SOCK_STREAM);
    if (fd < 0) {
        if (detail != nullptr) *detail = "worker socket unavailable";
        return false;
    }

    timeval timeout{kWorkerTimeoutSeconds, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    bool ok = WriteAll(fd, "PING\n", 5);
    std::string reply;
    if (ok) ok = ReadBounded(fd, &reply, kMaxWorkerReplyBytes);
    close(fd);

    if (ok && reply == "NOT_READY\n") {
        if (detail != nullptr) *detail = "worker reachable; install protocol disabled";
        return true;
    }
    if (detail != nullptr) {
        *detail = ok ? "unexpected worker protocol response" : "worker request timed out or failed";
    }
    return false;
}

class JournalStore {
public:
    bool LoadOrCreate() {
        std::lock_guard<std::mutex> lock(mutex_);
        const int directory = OpenDirectory();
        if (directory < 0) {
            journal_.valid = false;
            journal_.state = "unknown";
            journal_.error = "journal directory unavailable";
            return false;
        }

        const int fd = openat(directory, kJournalName,
                              O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0 && errno == ENOENT) {
            journal_ = Journal{};
            const bool saved = SaveLocked(directory);
            close(directory);
            if (!saved) {
                journal_.valid = false;
                journal_.state = "unknown";
                journal_.error = "initial journal could not be persisted";
            }
            return saved;
        }
        if (fd < 0) {
            close(directory);
            journal_.valid = false;
            journal_.state = "unknown";
            journal_.error = "journal could not be opened";
            return false;
        }

        struct stat fileStat {};
        std::string data;
        const bool safeFile =
                fstat(fd, &fileStat) == 0 && S_ISREG(fileStat.st_mode) &&
                fileStat.st_uid == kSystemUid &&
                (fileStat.st_mode & 0077) == 0;
        const bool readOk = safeFile && ReadBounded(fd, &data, kMaxJournalBytes);
        close(fd);
        close(directory);

        if (!readOk || !ParseJournal(data, &journal_)) {
            journal_.valid = false;
            journal_.state = "unknown";
            journal_.error = "journal is malformed or has unsafe ownership";
            return false;
        }

        if (journal_.state == "starting" || journal_.state == "running") {
            uint64_t actualStartTime = 0;
            if (journal_.workerPid <= 0 ||
                !ReadProcessStartTime(journal_.workerPid, &actualStartTime) ||
                actualStartTime != journal_.workerStartTime) {
                journal_.state = "unknown";
                journal_.valid = false;
                journal_.error = "worker identity cannot be verified after broker restart";
            } else {
                // The current worker protocol cannot yet prove which operation
                // it owns. A matching PID alone is not sufficient to resume.
                journal_.state = "unknown";
                journal_.valid = false;
                journal_.error = "worker is alive but operation ownership is unverified";
            }
        }
        return journal_.valid;
    }

    Journal Snapshot() {
        std::lock_guard<std::mutex> lock(mutex_);
        return journal_;
    }

private:
    int OpenDirectory() const {
        const int fd = open(kJournalDirectory,
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return -1;
        struct stat st {};
        if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) ||
            st.st_uid != kSystemUid || (st.st_mode & 0077) != 0) {
            close(fd);
            return -1;
        }
        return fd;
    }

    bool SaveLocked(int directory) {
        static uint32_t sequence = 0;
        char tempName[96];
        snprintf(tempName, sizeof(tempName), ".journal.tmp.%d.%u",
                 getpid(), ++sequence);
        const int fd = openat(directory, tempName,
                              O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                              0600);
        if (fd < 0) return false;

        const std::string data = SerializeJournal(journal_);
        bool ok = WriteAll(fd, data.data(), data.size()) && fsync(fd) == 0;
        if (close(fd) != 0) ok = false;
        if (ok && renameat(directory, tempName, directory, kJournalName) != 0) {
            ok = false;
        }
        if (ok && fsync(directory) != 0) ok = false;
        if (!ok) (void)unlinkat(directory, tempName, 0);
        return ok;
    }

    std::mutex mutex_;
    Journal journal_;
};

JournalStore gJournal;

InstallerStatus ToStatus(const Journal& journal, bool workerAlive,
                         const std::string& workerDetail) {
    InstallerStatus status;
    status.operationId = journal.operationId;
    status.state = journal.valid ? journal.state : "unknown";
    status.percent = journal.percent;
    status.message = !journal.error.empty()
                             ? journal.error
                             : (workerDetail.empty() ? "No installation is running"
                                                     : workerDetail);
    status.exitCode = journal.exitCode;
    status.workerAlive = workerAlive;
    status.logOffset = journal.logOffset;
    return status;
}

class InstallerService final : public BnInstallerService {
public:
    ndk::ScopedAStatus startInstall(const std::string& targetDisk,
                                    std::string* outOperationId) override {
        (void)targetDisk;
        if (outOperationId != nullptr) outOperationId->clear();
        // Worker reports NOT_READY. Never fall back to the legacy property
        // trigger and never begin a partition write from this stage.
        return ndk::ScopedAStatus::fromExceptionCodeWithMessage(
                EX_UNSUPPORTED_OPERATION,
                "Installer worker protocol is not enabled; no disk operation was started");
    }

    ndk::ScopedAStatus getCurrentStatus(InstallerStatus* out) override {
        if (out == nullptr) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        const Journal journal = gJournal.Snapshot();
        std::string detail;
        const bool workerAlive = ProbeWorker(&detail);
        *out = ToStatus(journal, workerAlive, detail);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus getStatus(const std::string& operationId,
                                 InstallerStatus* out) override {
        if (out == nullptr || operationId.empty()) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        const Journal journal = gJournal.Snapshot();
        if (journal.operationId != operationId || !journal.valid) {
            *out = InstallerStatus{};
            out->operationId = operationId;
            out->state = "unknown";
            out->message = "Operation is not present in a verified journal";
            out->exitCode = -1;
            return ndk::ScopedAStatus::ok();
        }
        std::string detail;
        const bool workerAlive = ProbeWorker(&detail);
        *out = ToStatus(journal, workerAlive, detail);
        return ndk::ScopedAStatus::ok();
    }

    ndk::ScopedAStatus readLog(const std::string& operationId, int64_t offset,
                               int32_t maxBytes, InstallerLogChunk* out) override {
        (void)operationId;
        if (out == nullptr || offset < 0 || maxBytes < 0) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        // Log IPC is deliberately empty until a separately labelled,
        // bounded worker log store is implemented.
        out->data.clear();
        out->nextOffset = offset;
        out->eof = true;
        return ndk::ScopedAStatus::ok();
    }
};
}  // namespace

int main() {
    (void)gJournal.LoadOrCreate();
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    auto service = ndk::SharedRefBase::make<InstallerService>();
    const binder_status_t status =
            AServiceManager_addService(service->asBinder().get(), kServiceName);
    if (status != STATUS_OK) return 1;
    ABinderProcess_startThreadPool();
    ABinderProcess_joinThreadPool();
    return 0;
}
