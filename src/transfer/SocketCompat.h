#pragma once

#ifdef _WIN32

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <sys/stat.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

using SocketHandle = SOCKET;
#define SCADUP_INVALID_SOCKET INVALID_SOCKET

// Match common/Scadup.h (Win64 needs a 64-bit ssize_t): both headers must be
// includable in one translation unit.
#ifdef _MSC_VER
typedef SSIZE_T ssize_t;
#else
typedef int ssize_t;
#endif
typedef int socklen_t;

#define SHUT_RDWR SD_BOTH
#define MSG_NOSIGNAL 0
#define IFF_UP 1
#ifndef NI_MAXHOST
#define NI_MAXHOST 1025
#endif

#define F_GETFL 0
#define F_SETFL 1
#define O_NONBLOCK 1

#define pollfd WSAPOLLFD
#define poll(fds, nfds, timeout) \
    WSAPoll(reinterpret_cast<WSAPOLLFD*>(fds), static_cast<ULONG>(nfds), static_cast<INT>(timeout))

#undef gai_strerror
#define gai_strerror(err) gai_strerrorA(err)

static inline std::atomic<int>& scadup_socketRefCount()
{
    static std::atomic<int> count(0);
    return count;
}

static inline void scadup_socketInit()
{
    if (scadup_socketRefCount().fetch_add(1) == 0) {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
    }
}

static inline void scadup_socketCleanup()
{
    if (scadup_socketRefCount().fetch_sub(1) == 1) WSACleanup();
}

static inline const char* scadup_socketErrorText(int err)
{
    static thread_local char buffer[256];
    const DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(err), 0, buffer, sizeof(buffer) - 1, nullptr);
    if (n == 0) {
        snprintf(buffer, sizeof(buffer), "WSA error %d", err);
        return buffer;
    }
    size_t len = n;
    while (len > 0 && (buffer[len - 1] == '\r' || buffer[len - 1] == '\n')) buffer[--len] = '\0';
    return buffer;
}

static inline int scadup_lastError()
{
    return WSAGetLastError();
}

static inline const char* scadup_errorText(int err)
{
    return scadup_socketErrorText(err);
}

/** Text of the last socket error. The buffer is thread local and stays valid until
    the next call on this thread */
static inline const char* scadup_lastErrorText()
{
    return scadup_socketErrorText(WSAGetLastError());
}

#undef EINTR
#undef EAGAIN
#undef EWOULDBLOCK
#undef ENOTCONN
#undef EINPROGRESS
#undef EBADF
#define EINTR WSAEINTR
#define EAGAIN WSAEWOULDBLOCK
#define EWOULDBLOCK WSAEWOULDBLOCK
#define ENOTCONN WSAENOTCONN
#define EINPROGRESS WSAEINPROGRESS
#define EBADF WSAEBADF

static inline int scadup_fcntl(SocketHandle sock, int cmd, int arg)
{
    u_long nonBlocking = (cmd == F_SETFL && (arg & O_NONBLOCK)) ? 1UL : 0UL;
    return ioctlsocket(sock, FIONBIO, &nonBlocking) == 0 ? 0 : -1;
}
#define fcntl(sock, cmd, arg) scadup_fcntl((sock), (cmd), (arg))

static inline void scadup_close(SocketHandle sock)
{
    if (sock != SCADUP_INVALID_SOCKET) closesocket(sock);
}

static inline void scadup_sleepUs(unsigned long long us)
{
    Sleep(static_cast<DWORD>((us + 999) / 1000));
}

#define stat _stat
#define S_ISREG(mode) (((mode) & _S_IFMT) == _S_IFREG)

struct scadup_ifaddrs {
    struct scadup_ifaddrs* ifa_next;
    char* ifa_name;
    unsigned int ifa_flags;
    struct sockaddr* ifa_addr;
};

namespace scadup_socket_compat {

struct IfaddrsBlock {
    std::vector<struct scadup_ifaddrs> entries;
    std::vector<std::string> names;
    std::vector<struct sockaddr_in> addrs;
    std::vector<unsigned int> flags;
};

static inline std::map<struct scadup_ifaddrs*, IfaddrsBlock*>& ifaddrsBlocks()
{
    static std::map<struct scadup_ifaddrs*, IfaddrsBlock*> blocks;
    return blocks;
}

static inline std::mutex& ifaddrsMutex()
{
    static std::mutex mutex;
    return mutex;
}

} // namespace scadup_socket_compat

static inline int scadup_getifaddrs(struct scadup_ifaddrs** ifap)
{
    if (ifap == nullptr) return -1;
    *ifap = nullptr;

    ULONG size = 15000;
    std::unique_ptr<BYTE[]> buffer(new BYTE[size]);
    auto* addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.get());
    DWORD rc = GetAdaptersAddresses(AF_UNSPEC,
        GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
        nullptr, addresses, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buffer.reset(new BYTE[size]);
        addresses = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.get());
        rc = GetAdaptersAddresses(AF_UNSPEC,
            GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
            nullptr, addresses, &size);
    }
    if (rc != NO_ERROR) return -1;

    scadup_socket_compat::IfaddrsBlock* block = new scadup_socket_compat::IfaddrsBlock();
    for (auto* adapter = addresses; adapter != nullptr; adapter = adapter->Next) {
        for (auto* unicast = adapter->FirstUnicastAddress; unicast != nullptr; unicast = unicast->Next) {
            if (unicast->Address.lpSockaddr == nullptr ||
                unicast->Address.lpSockaddr->sa_family != AF_INET) continue;
            block->names.push_back(adapter->AdapterName);
            block->addrs.push_back(*reinterpret_cast<struct sockaddr_in*>(unicast->Address.lpSockaddr));
            block->flags.push_back(adapter->OperStatus == IfOperStatusUp ? IFF_UP : 0U);
        }
    }
    if (block->addrs.empty()) {
        delete block;
        return 0;
    }

    block->entries.resize(block->addrs.size());
    for (size_t i = 0; i < block->entries.size(); ++i) {
        block->entries[i].ifa_name = const_cast<char*>(block->names[i].c_str());
        block->entries[i].ifa_addr = reinterpret_cast<struct sockaddr*>(&block->addrs[i]);
        block->entries[i].ifa_flags = block->flags[i];
        block->entries[i].ifa_next = (i + 1 < block->entries.size()) ? &block->entries[i + 1] : nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(scadup_socket_compat::ifaddrsMutex());
        scadup_socket_compat::ifaddrsBlocks()[block->entries.data()] = block;
    }
    *ifap = block->entries.data();
    return 0;
}

static inline void scadup_freeifaddrs(struct scadup_ifaddrs* ifa)
{
    if (ifa == nullptr) return;
    scadup_socket_compat::IfaddrsBlock* block = nullptr;
    {
        std::lock_guard<std::mutex> lock(scadup_socket_compat::ifaddrsMutex());
        auto& blocks = scadup_socket_compat::ifaddrsBlocks();
        auto it = blocks.find(ifa);
        if (it != blocks.end()) {
            block = it->second;
            blocks.erase(it);
        }
    }
    delete block;
}

#else // _WIN32

#include <unistd.h>
#include <sys/socket.h>
#include <ifaddrs.h>
#include <cerrno>
#include <cstring>
#include <ctime>

using SocketHandle = int;
#define SCADUP_INVALID_SOCKET (-1)
#define scadup_ifaddrs ifaddrs

static inline int scadup_getifaddrs(struct ifaddrs** ifap) { return ::getifaddrs(ifap); }
static inline void scadup_freeifaddrs(struct ifaddrs* ifa) { ::freeifaddrs(ifa); }

static inline void scadup_socketInit() {}
static inline void scadup_socketCleanup() {}

static inline int scadup_lastError()
{
    return errno;
}

static inline const char* scadup_errorText(int err)
{
    return strerror(err);
}

/** Text of the last socket error. The buffer is thread local and stays valid until
    the next call on this thread */
static inline const char* scadup_lastErrorText()
{
    return strerror(errno);
}

static inline void scadup_close(SocketHandle sock)
{
    if (sock >= 0) ::close(sock);
}

static inline void scadup_sleepUs(unsigned long long us)
{
    struct timespec nap;
    nap.tv_sec = static_cast<time_t>(us / 1000000ULL);
    nap.tv_nsec = static_cast<long>((us % 1000000ULL) * 1000ULL);
    nanosleep(&nap, nullptr);
}

#endif // _WIN32
