#pragma once

#include <sys/socket.h>

// Android x86-64 libc/libm overrides. A null result means host passthrough.
void* stain_bionic(const char* name);

namespace stain::bionic {
// The order of the two pointer fields differs from glibc's addrinfo.
struct Address {
    int flags, family, type, protocol;
    socklen_t len;
    char* canon;
    sockaddr* addr;
    Address* next;
};
static_assert(sizeof(Address) == 48);
}  // namespace stain::bionic
