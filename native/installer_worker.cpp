/*
 * Copyright (C) 2027 Trogdor Android Installer contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Unprivileged installer protocol endpoint.
 *
 * PREPARE only allocates a short-lived in-memory operation identity. No disk
 * access, property writes, process execution, or installation is performed.
 */
#include <cutils/sockets.h>

#include <sys/random.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>

namespace {
constexpr char kSocketName[] = "installer_worker";
constexpr char kExpectedPeerContext[] = "u:r:installer_broker:s0";
constexpr uid_t kSystemUid = 1000;
constexpr size_t kMaxRequestBytes = 256;
constexpr size_t kMaxTargetBytes = 64;

struct PreparedOperation {
    bool active = false;
    std::string id;
    std::string target;
    pid_t pid = 0;
    uint64_t startTime = 0;
};

PreparedOperation gOperation;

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
    if (!gOperation.active) return "STATUS 1 none\n";
    std::ostringstream out;
    out << "STATUS 1 prepared " << gOperation.id << " "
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
        if (!IsWholeDiskTarget(target)) {
            Reply(fd, "ERR INVALID_TARGET\n");
        } else if (gOperation.active) {
            Reply(fd, "ERR BUSY\n");
        } else {
            uint64_t startTime = 0;
            std::string operationId;
            if (!ReadSelfStartTime(&startTime) || !MakeOperationId(&operationId)) {
                Reply(fd, "ERR IDENTITY_UNAVAILABLE\n");
            } else {
                gOperation.active = true;
                gOperation.id = operationId;
                gOperation.target = target;
                gOperation.pid = getpid();
                gOperation.startTime = startTime;
                std::ostringstream out;
                out << "READY 1 " << gOperation.id << " "
                    << gOperation.pid << " " << gOperation.startTime << "\n";
                Reply(fd, out.str());
            }
        }
        close(fd);
        return;
    }

    if (request.compare(0, 9, "STATUS 1 ") == 0) {
        const std::string requestedId = request.substr(9);
        if (gOperation.active && requestedId == gOperation.id) {
            Reply(fd, CurrentStatus());
        } else {
            Reply(fd, "ERR UNKNOWN_OPERATION\n");
        }
        close(fd);
        return;
    }

    if (request.compare(0, 8, "ABORT 1 ") == 0) {
        const std::string requestedId = request.substr(8);
        if (!gOperation.active) {
            Reply(fd, "ABORTED 1 " + requestedId + "\n");
        } else if (requestedId == gOperation.id) {
            gOperation = PreparedOperation{};
            Reply(fd, "ABORTED 1 " + requestedId + "\n");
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
