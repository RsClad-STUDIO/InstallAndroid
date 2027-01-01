/*
 * Copyright (C) 2027 Trogdor Android Installer contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Dedicated installer worker endpoint.
 *
 * This stage only establishes a narrowly reachable local IPC endpoint. It
 * deliberately performs no storage operations and runs without Linux
 * capabilities. The broker remains fail-closed until the durable operation
 * journal and the worker's disk-operation protocol are implemented.
 */
#include <cutils/sockets.h>

#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>

namespace {
constexpr char kSocketName[] = "installer_worker";
constexpr char kExpectedPeerContext[] = "u:r:installer_broker:s0";
constexpr uid_t kSystemUid = 1000;
constexpr size_t kMaxRequestBytes = 64;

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
    if (request == nullptr) {
        return false;
    }

    request->clear();
    char buffer[32];
    while (request->size() < kMaxRequestBytes) {
        const ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }

        for (ssize_t i = 0; i < count; ++i) {
            if (buffer[i] == '\n') {
                return true;
            }
            request->push_back(buffer[i]);
            if (request->size() >= kMaxRequestBytes) {
                return false;
            }
        }
    }
    return false;
}

void Reply(int fd, const char* response) {
    const size_t length = strlen(response);
    size_t offset = 0;
    while (offset < length) {
        const ssize_t count = send(fd, response + offset, length - offset,
                                   MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return;
        }
        offset += static_cast<size_t>(count);
    }
}

void HandleClient(int fd) {
    timeval timeout{2, 0};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    if (!IsTrustedBroker(fd)) {
        close(fd);
        return;
    }

    std::string request;
    if (!ReadRequest(fd, &request)) {
        Reply(fd, "ERR INVALID_REQUEST\n");
    } else if (request == "PING") {
        Reply(fd, "NOT_READY\n");
    } else {
        // No START or arbitrary command is accepted in this stage.
        Reply(fd, "ERR NOT_READY\n");
    }
    close(fd);
}
}  // namespace

int main() {
    const int listener = android_get_control_socket(kSocketName);
    if (listener < 0) {
        return 1;
    }

    for (;;) {
        const int client = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0) {
            if (errno == EINTR) {
                continue;
            }
            return 1;
        }
        HandleClient(client);
    }
}
