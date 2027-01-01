/*
 * Copyright (C) 2027 Trogdor Android Installer contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Unprivileged installer protocol endpoint.
 *
 * PREPARE reserves an operation identity only. The durable state journal
 * prevents a restarted worker from silently forgetting an unresolved
 * reservation. No disk access, property writes, process execution, or install
 * operation is performed in this protocol stage.
 */
#include <cutils/sockets.h>

#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <map>

namespace {
constexpr char kSocketName[] = "installer_worker";
constexpr char kExpectedPeerContext[] = "u:r:installer_broker:s0";
constexpr char kStateDirectory[] = "/metadata/installer_worker";
constexpr char kStateFile[] = "state";
constexpr uid_t kSystemUid = 1000;
constexpr size_t kMaxRequestBytes = 256;
constexpr size_t kMaxStateBytes = 512;
constexpr size_t kMaxTargetBytes = 64;

struct OperationState {
    std::string state = "idle";
    std::string id;
    std::string target;
    pid_t pid = 0;
    uint64_t startTime = 0;
    bool valid = true;
};

OperationState gOperation;

bool ReadSelfStartTime(uint64_t* startTime) {
    if (startTime == nullptr) return false;
    FILE* file = fopen("/proc/self/stat", "r");
    if (file == nullptr) return false;
    char buffer[4096] = {};
    const bool readOk = fgets(buffer, sizeof(buffer), file) != nullptr;
    fclose(file);
    if (!readOk) return false;

    const std::string content(buffer);
    const size_t closeParen = content.rfind(')');
    if (closeParen == std::string::npos || closeParen + 1 >= content.size()) {
        return false;
    }
    std::istringstream fields(content.substr(closeParen + 1));
    std::string token;
    for (int field = 3; field <= 22; ++field) {
        if (!(fields >> token)) return false;
        if (field == 22) {
            if (token.empty() || token[0] == '-') return false;
            char* end = nullptr;
            errno = 0;
            const unsigned long long value = strtoull(token.c_str(), &end, 10);
            if (errno != 0 || end == token.c_str() || *end != '\0') return false;
            *startTime = static_cast<uint64_t>(value);
            return *startTime != 0;
        }
    }
    return false;
}

bool IsWholeDiskTarget(const std::string& input) {
    std::string name = input;
    constexpr char prefix[] = "/dev/block/";
    if (name.compare(0, sizeof(prefix) - 1, prefix) == 0) {
        name.erase(0, sizeof(prefix) - 1);
    }
    if (name.empty() || name.size() > kMaxTargetBytes) return false;

    if (name.compare(0, 6, "mmcblk") == 0) {
        const std::string digits = name.substr(6);
        return !digits.empty() && digits.size() <= 2 &&
               digits.find_first_not_of("0123456789") == std::string::npos;
    }
    if (name.compare(0, 4, "nvme") == 0) {
        size_t pos = 4;
        const size_t controllerStart = pos;
        while (pos < name.size() && name[pos] >= '0' && name[pos] <= '9') ++pos;
        if (pos == controllerStart || pos >= name.size() || name[pos++] != 'n') return false;
        const size_t namespaceStart = pos;
        while (pos < name.size() && name[pos] >= '0' && name[pos] <= '9') ++pos;
        return pos == name.size() && pos > namespaceStart;
    }
    return name.size() == 3 && name.compare(0, 2, "sd") == 0 &&
           name[2] >= 'a' && name[2] <= 'z';
}

bool MakeOperationId(std::string* id) {
    if (id == nullptr) return false;
    uint8_t bytes[16] = {};
    size_t offset = 0;
    while (offset < sizeof(bytes)) {
        const ssize_t count = getrandom(bytes + offset, sizeof(bytes) - offset, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<size_t>(count);
    }

    static constexpr char hex[] = "0123456789abcdef";
    id->clear();
    id->reserve(32);
    for (uint8_t byte : bytes) {
        id->push_back(hex[(byte >> 4) & 0x0f]);
        id->push_back(hex[byte & 0x0f]);
    }
    return true;
}

bool IsOperationId(const std::string& value) {
    if (value.size() != 32) return false;
    for (const unsigned char c : value) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool IsTrustedBroker(int fd) {
    struct ucred credentials {};
    socklen_t credentialsSize = sizeof(credentials);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials,
                   &credentialsSize) != 0 ||
        credentials.uid != kSystemUid) {
        return false;
    }

    char peerContext[256] = {};
    socklen_t contextSize = sizeof(peerContext);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERSEC, peerContext,
                   &contextSize) != 0) {
        return false;
    }

    const size_t contextLength =
            strnlen(peerContext, contextSize < sizeof(peerContext)
                                         ? contextSize
                                         : sizeof(peerContext));
    return std::string(peerContext, contextLength) == kExpectedPeerContext;
}

bool ReadRequest(int fd, std::string* request) {
    if (request == nullptr) return false;
    request->clear();
    while (request->size() < kMaxRequestBytes) {
        char byte = 0;
        const ssize_t count = recv(fd, &byte, 1, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count != 1) return false;
        if (byte == '\n') return true;
        if (byte == '\r' || byte == '\0') return false;
        request->push_back(byte);
    }
    return false;
}

bool WriteAll(int fd, const std::string& data) {
    size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t count = write(fd, data.data() + offset, data.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<size_t>(count);
    }
    return true;
}

int OpenStateDirectory() {
    const int fd = open(kStateDirectory,
                        O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != kSystemUid || st.st_gid != kSystemUid || (st.st_mode & 0077) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

std::string SerializeState(const OperationState& state) {
    std::ostringstream out;
    out << "version=1\n"
        << "state=" << state.state << "\n"
        << "operation_id=" << (state.id.empty() ? "-" : state.id) << "\n"
        << "target=" << (state.target.empty() ? "-" : state.target) << "\n"
        << "pid=" << state.pid << "\n"
        << "start_time=" << state.startTime << "\n";
    return out.str();
}

bool ParseUnsigned(const std::string& value, uint64_t* result) {
    if (result == nullptr || value.empty() ||
        value.find_first_not_of("0123456789") != std::string::npos) return false;
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = strtoull(value.c_str(), &end, 10);
    if (errno != 0 || end == value.c_str() || *end != '\0') return false;
    *result = static_cast<uint64_t>(parsed);
    return true;
}

bool ParseState(const std::string& data, OperationState* state) {
    if (state == nullptr || data.empty() || data.back() != '\n') return false;
    std::istringstream input(data);
    std::map<std::string, std::string> fields;
    std::string line;
    while (std::getline(input, line)) {
        const size_t separator = line.find('=');
        if (separator == std::string::npos || separator == 0 ||
            separator + 1 >= line.size()) return false;
        const std::string key = line.substr(0, separator);
        const std::string value = line.substr(separator + 1);
        if (!fields.emplace(key, value).second) return false;
    }
    if (fields.size() != 6 || fields["version"] != "1" ||
        (fields["state"] != "idle" && fields["state"] != "starting" &&
         fields["state"] != "prepared" && fields["state"] != "aborting" &&
         fields["state"] != "aborted" && fields["state"] != "unknown")) {
        return false;
    }

    uint64_t pid = 0, startTime = 0;
    if (!ParseUnsigned(fields["pid"], &pid) || pid > INT32_MAX ||
        !ParseUnsigned(fields["start_time"], &startTime)) return false;

    const std::string id = fields["operation_id"] == "-"
                                   ? "" : fields["operation_id"];
    const std::string target = fields["target"] == "-"
                                   ? "" : fields["target"];
    if ((!id.empty() && !IsOperationId(id)) ||
        (!target.empty() && !IsWholeDiskTarget(target))) return false;

    const std::string& phase = fields["state"];
    if (phase == "idle") {
        if (!id.empty() || !target.empty() || pid != 0 || startTime != 0) return false;
    } else if (phase == "unknown" && id.empty()) {
        if (pid != 0 || startTime != 0) return false;
    } else if (id.empty() || target.empty() || pid == 0 || startTime == 0) {
        return false;
    }

    state->state = phase;
    state->id = id;
    state->target = target;
    state->pid = static_cast<pid_t>(pid);
    state->startTime = startTime;
    state->valid = true;
    return true;
}

bool PersistState() {
    const int directory = OpenStateDirectory();
    if (directory < 0) return false;

    static uint32_t sequence = 0;
    char tempName[96];
    snprintf(tempName, sizeof(tempName), ".state.tmp.%d.%u",
             getpid(), ++sequence);
    const int fd = openat(directory, tempName,
                          O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                          0600);
    if (fd < 0) {
        close(directory);
        return false;
    }

    const std::string data = SerializeState(gOperation);
    bool ok = WriteAll(fd, data) && fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    if (ok && renameat(directory, tempName, directory, kStateFile) != 0) ok = false;
    if (ok && fsync(directory) != 0) ok = false;
    if (!ok) (void)unlinkat(directory, tempName, 0);
    close(directory);
    return ok;
}

bool LoadState() {
    const int directory = OpenStateDirectory();
    if (directory < 0) return false;

    const int fd = openat(directory, kStateFile,
                          O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 && errno == ENOENT) {
        gOperation = OperationState{};
        const bool saved = PersistState();
        close(directory);
        return saved;
    }
    if (fd < 0) {
        close(directory);
        return false;
    }

    struct stat st {};
    bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
              st.st_uid == kSystemUid && (st.st_mode & 0077) == 0 &&
              st.st_size > 0 && static_cast<uint64_t>(st.st_size) <= kMaxStateBytes;
    std::string data;
    if (ok) {
        data.resize(static_cast<size_t>(st.st_size));
        size_t offset = 0;
        while (offset < data.size()) {
            const ssize_t count = read(fd, &data[offset], data.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) {
                ok = false;
                break;
            }
            offset += static_cast<size_t>(count);
        }
    }
    close(fd);
    close(directory);

    OperationState loaded;
    if (!ok || !ParseState(data, &loaded)) {
        gOperation = OperationState{};
        gOperation.state = "unknown";
        gOperation.valid = false;
        (void)PersistState();
        return false;
    }

    gOperation = loaded;
    // A prepared/starting/aborting reservation from a previous process cannot
    // be adopted by a new worker instance. Preserve its identity but block
    // future PREPARE requests until explicit recovery is implemented.
    if (gOperation.state == "prepared" || gOperation.state == "starting" ||
        gOperation.state == "aborting") {
        gOperation.state = "unknown";
        gOperation.valid = false;
        (void)PersistState();
        return false;
    }
    return gOperation.valid;
}

void Reply(int fd, const std::string& response) {
    size_t offset = 0;
    while (offset < response.size()) {
        const ssize_t count = send(fd, response.data() + offset,
                                   response.size() - offset, MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return;
        offset += static_cast<size_t>(count);
    }
}

std::string CurrentStatus() {
    std::ostringstream out;
    out << "STATUS 1 " << gOperation.state << " "
        << (gOperation.id.empty() ? "-" : gOperation.id) << " "
        << gOperation.pid << " " << gOperation.startTime << "\n";
    return out.str();
}

void HandleClient(int fd) {
    timeval timeout{2, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    if (!IsTrustedBroker(fd)) {
        close(fd);
        return;
    }

    std::string request;
    if (!ReadRequest(fd, &request)) {
        Reply(fd, "ERR INVALID_REQUEST\n");
        close(fd);
        return;
    }

    if (request == "PING 1") {
        uint64_t startTime = 0;
        if (!ReadSelfStartTime(&startTime)) {
            Reply(fd, "ERR IDENTITY_UNAVAILABLE\n");
        } else {
            std::ostringstream out;
            out << "PONG 1 " << getpid() << " " << startTime << "\n";
            Reply(fd, out.str());
        }
        close(fd);
        return;
    }

    if (request == "STATUS_CURRENT 1") {
        Reply(fd, CurrentStatus());
        close(fd);
        return;
    }

    if (request.compare(0, 10, "PREPARE 1 ") == 0) {
        const std::string target = request.substr(10);
        if (!gOperation.valid) {
            Reply(fd, "ERR RECOVERY_REQUIRED\n");
        } else if (!IsWholeDiskTarget(target)) {
            Reply(fd, "ERR INVALID_TARGET\n");
        } else if (gOperation.state != "idle" && gOperation.state != "aborted") {
            Reply(fd, "ERR BUSY\n");
        } else {
            uint64_t startTime = 0;
            std::string operationId;
            if (!ReadSelfStartTime(&startTime) || !MakeOperationId(&operationId)) {
                Reply(fd, "ERR IDENTITY_UNAVAILABLE\n");
            } else {
                gOperation.state = "starting";
                gOperation.id = operationId;
                gOperation.target = target;
                gOperation.pid = getpid();
                gOperation.startTime = startTime;
                if (!PersistState()) {
                    gOperation.state = "unknown";
                    gOperation.valid = false;
                    (void)PersistState();
                    Reply(fd, "ERR STATE_PERSIST_FAILED\n");
                } else {
                    gOperation.state = "prepared";
                    if (!PersistState()) {
                        gOperation.state = "unknown";
                        gOperation.valid = false;
                        (void)PersistState();
                        Reply(fd, "ERR STATE_PERSIST_FAILED\n");
                    } else {
                        Reply(fd, "READY 1 " + gOperation.id + " " +
                                      std::to_string(gOperation.pid) + " " +
                                      std::to_string(gOperation.startTime) + "\n");
                    }
                }
            }
        }
        close(fd);
        return;
    }

    if (request.compare(0, 9, "STATUS 1 ") == 0) {
        const std::string requestedId = request.substr(9);
        if (requestedId == gOperation.id &&
            (gOperation.state == "prepared" || gOperation.state == "aborted" ||
             gOperation.state == "unknown")) {
            Reply(fd, CurrentStatus());
        } else {
            Reply(fd, "ERR UNKNOWN_OPERATION\n");
        }
        close(fd);
        return;
    }

    if (request.compare(0, 8, "ABORT 1 ") == 0) {
        const std::string requestedId = request.substr(8);
        if (requestedId == gOperation.id && gOperation.state == "aborted") {
            Reply(fd, "ABORTED 1 " + requestedId + "\n");
        } else if (requestedId == gOperation.id && gOperation.state == "prepared") {
            gOperation.state = "aborting";
            if (!PersistState()) {
                gOperation.state = "unknown";
                gOperation.valid = false;
                (void)PersistState();
                Reply(fd, "ERR STATE_PERSIST_FAILED\n");
            } else {
                gOperation.state = "aborted";
                if (!PersistState()) {
                    gOperation.state = "unknown";
                    gOperation.valid = false;
                    (void)PersistState();
                    Reply(fd, "ERR STATE_PERSIST_FAILED\n");
                } else {
                    Reply(fd, "ABORTED 1 " + requestedId + "\n");
                }
            }
        } else {
            Reply(fd, "ERR UNKNOWN_OPERATION\n");
        }
        close(fd);
        return;
    }

    // There is intentionally no COMMIT/START operation in this stage.
    Reply(fd, "ERR UNSUPPORTED\n");
    close(fd);
}
}  // namespace

int main() {
    if (!LoadState()) {
        // Keep the endpoint alive for diagnostics, but all state-changing
        // requests remain blocked while the durable journal is untrusted.
        gOperation.valid = false;
        if (gOperation.state != "unknown") gOperation.state = "unknown";
    }

    const int listener = android_get_control_socket(kSocketName);
    if (listener < 0) return 1;

    for (;;) {
        const int client = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR) continue;
            return 1;
        }
        HandleClient(client);
    }
}
