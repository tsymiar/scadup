//
// Created by Shenyrion on 2025.
//
// Protocol and state machine aligned with Mac/Transfer's TransferEngine: 64-byte big-endian header,
// sanitized file names, chunks sized by the remaining bytes, CMD_CANCEL/CMD_DELETE, the original
// name kept on disk with a suffix on collision, UDP 8801 beacons for LAN discovery.
//

#include "FileMsgSocket.h"
#include "SocketCompat.h"

#ifndef _WIN32
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <netdb.h>
#include <poll.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/stat.h>
#endif
#include <cstring>
#include <cerrno>
#include <cstdio>
#include <chrono>
#include <algorithm>
#include <memory>
#include <vector>
#include <map>
#include <sstream>

// C++11 needs a definition for static constexpr members (when their address is taken)
constexpr const char* FileMsgSocket::DISCOVERY_MAGIC;

// --- Helper: fill FileHeader with common defaults ---
static inline void fillHeader(FileHeader& h, uint16_t cmd) {
    memset(&h, 0, sizeof(h));
    memcpy(h.magic, kProtocolMagic, sizeof(kProtocolMagic));
    h.version = PROTOCOL_VERSION;
    h.cmd = cmd;
}

// IEEE CRC32 (0xEDB88320), matching zlib; header crc32=0 skips the check.
static uint32_t calcCrc32(uint32_t state, const char* data, size_t len)
{
    static const struct CrcTable {
        uint32_t v[256];
        CrcTable()
        {
            for (uint32_t i = 0; i < 256; ++i) {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k) {
                    c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                }
                v[i] = c;
            }
        }
    } table;

    uint32_t c = state ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = table.v[(c ^ static_cast<uint8_t>(data[i])) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

static void setChunkCrc(FileHeader& h, uint32_t crc) { h.crc32 = crc; }
static uint32_t getChunkCrc(const FileHeader& h) { return h.crc32; }

// --- Byte order conversion ---
// The header always travels big endian (network byte order), otherwise devices with a
// different byte order cannot read it at all
static uint64_t hton64(uint64_t v)
{
    const uint16_t one = 1;
    const bool littleEndian = *(reinterpret_cast<const uint8_t*>(&one)) == 1;
    if (!littleEndian) {
        return v;
    }
    return ((uint64_t)htonl((uint32_t)(v & 0xFFFFFFFFu)) << 32)
        | (uint64_t)htonl((uint32_t)(v >> 32));
}

static void headerToNet(FileHeader& h)
{
    h.cmd          = htons(h.cmd);
    h.fileNameLen  = htonl(h.fileNameLen);
    h.fileSize     = hton64(h.fileSize);
    h.chunkSize    = htonl(h.chunkSize);
    h.chunkCount   = htonl(h.chunkCount);
    h.currentChunk = htonl(h.currentChunk);
    h.transSize    = hton64(h.transSize);
    h.crc32 = htonl(h.crc32);
}

/// The conversion is symmetric: the same function converts network order to host order.
static void headerToHost(FileHeader& h) { headerToNet(h); }

/** The header as it goes on the wire. The in-memory copy stays in host order, which
    keeps logging and comparing easy. */
static FileHeader toNet(const FileHeader& header)
{
    FileHeader net = header;
    headerToNet(net);
    return net;
}

// --- File name sanitizing ---
// The file name from the peer is untrusted: every path component must be stripped,
// otherwise "../../.ssh/authorized_keys" writes anywhere the process may write
static std::string sanitizeFileName(const std::string& name)
{
    size_t pos = name.find_last_of("/\\");
    std::string base = (pos != std::string::npos) ? name.substr(pos + 1) : name;

    std::string out;
    out.reserve(base.size());
    for (unsigned char c : base) {
        if (c < 32 || c == 127 || c == '/' || c == '\\' || c == ':') {
            out += '_';
        } else {
            out += (char)c;
        }
    }
    if (out.empty() || out == "." || out == "..") {
        out = "received_file";
    }
    if (out.size() > 255) {
        out = out.substr(0, 255);
    }
    return out;
}

// The directory may be empty, relative, absolute, with or without a trailing
// separator; normalize it to end with '/'
static std::string normalizeDir(const std::string& dir)
{
    std::string d = dir.empty() ? "./" : dir;
    if (d.back() != '/' && d.back() != '\\') {
        d += '/';
    }
    return d;
}

// Keeps the original name and appends -1/-2 before the extension on a clash;
// every returned candidate is free
static std::string uniqueSavePath(const std::string& path, const std::string& name)
{
    const std::string root = normalizeDir(path);
    std::string base = sanitizeFileName(name);

    // Reserve room for the -N suffix so the result stays within NAME_MAX(255)
    constexpr size_t kNameMax = 255;
    constexpr size_t kSuffixMax = 12;
    if (base.size() > kNameMax - kSuffixMax) {
        base.resize(kNameMax - kSuffixMax);
    }
    std::string stem = base, ext;
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        stem = base.substr(0, dot);
        ext = base.substr(dot);
    }

    std::string candidate = root + base;
    struct stat st {};
    for (int i = 1; stat(candidate.c_str(), &st) == 0; ++i) {
        candidate = root + stem + "-" + std::to_string(i) + ext;
    }
    return candidate;
}

static uint64_t epochMillis()
{
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// --- Reliable send helper ---
// send() returns only what it sent, so sendAll loops until everything is out or an
// error occurs (symmetric to recvAll). Returns 0 on success, -1 on failure.
static int sendAll(SocketHandle sock, const void* buf, size_t len)
{
    size_t total = 0;
    while (total < len) {
#ifdef MSG_NOSIGNAL
        ssize_t ret = send(sock, (const char*)buf + total, static_cast<int>(len - total), MSG_NOSIGNAL);
#else
        ssize_t ret = send(sock, (const char*)buf + total, static_cast<int>(len - total), 0);
#endif
        if (ret < 0) {
            if (scadup_lastError() == EINTR) {
                continue;  // interrupted by a signal, retry
            }
            // EAGAIN/EWOULDBLOCK means SO_SNDTIMEO fired (the peer is not reading).
            // Never continue here: on a blocking socket that turns into a busy loop and the
            // sender hangs forever
            return -1;
        }
        if (ret == 0) {
            return -1;  // send returned 0, the connection is closed
        }
        total += (size_t)ret;
    }
    return 0;
}

// --- Reliable recv helper ---
// poll() plus a manual read loop instead of MSG_WAITALL (SO_RCVTIMEO combined with
// MSG_WAITALL does not behave portably).
// Returns: >0 bytes read (should equal len), 0 peer closed (EOF/POLLHUP),
//          -1 idle timeout (retryable), -2 other error,
//          -3 runFlag was cleared (stopped on purpose; true keeps running)
static int recvAll(SocketHandle sock, void* buf, size_t len, int timeoutMs,
                   const std::atomic<bool>* runFlag = nullptr)
{
    struct pollfd pfd {};
    pfd.fd = sock;
    pfd.events = POLLIN;

    size_t total = 0;
    while (total < len) {
        // Run flag cleared: return right away instead of waiting out the poll timeout
        if (runFlag != nullptr && !runFlag->load()) return -3;
        int pr = poll(&pfd, 1, timeoutMs);
        if (runFlag != nullptr && !runFlag->load()) return -3;
        if (pr == 0) {
            // An idle timeout with nothing read is normal keepalive; a timeout after a partial
            // frame is a protocol desync and must not be reported as idle (-1), or the caller
            // takes the remaining bytes for the next header
            return total > 0 ? -2 : -1;
        }
        if (pr < 0) {
            if (scadup_lastError() == EINTR) continue;  // interrupted by a signal, retry
            return -2;  // poll error
        }
        // poll returns POLLNVAL once stopServer closed the fd. The old code neither handled
        // nor exited on it and spun forever, so stopServer's f.wait() never saw
        // clientHandler finish
        if (pfd.revents & POLLNVAL) return -2;
        // Read the data before checking for a disconnect, so POLLIN|POLLHUP together does
        // not drop data
        if (pfd.revents & POLLIN) {
            ssize_t ret = recv(sock, (char*)buf + total, static_cast<int>(len - total), 0);
            if (ret == 0) {
                return 0;  // EOF, the peer closed normally
            }
            if (ret < 0) {
                if (scadup_lastError() == EAGAIN || scadup_lastError() == EWOULDBLOCK || scadup_lastError() == EINTR) {
                    continue;  // temporary error, retry
                }
                return -2;  // recv error
            }
            total += ret;
            continue;
        }
        if (pfd.revents & (POLLHUP | POLLERR)) {
            return 0;  // peer closed (the buffer is drained)
        }
    }
    return (int)total;
}

// --- ClientSessionMgr ---

/** Closes the receive stream of a session if it is open */
static void closeRecvFile(ClientSession* session)
{
    if (session != nullptr && session->recvFile.is_open())
        session->recvFile.close();
}

void ClientSessionMgr::addSession(SocketHandle sock, const std::string& ip, unsigned short port)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::unique_ptr<ClientSession> session(new ClientSession());
    session->sock = sock;
    session->clientIp = ip;
    session->clientPort = port;
    session->active = true;
    m_sessions[sock] = std::move(session);

    auto it = std::find_if(m_recent.begin(), m_recent.end(),
        [&ip](const ClientInfo& c) { return c.ip == ip; });
    if (it == m_recent.end()) {
        // Keep the 20 most recent devices and drop the least recently connected
        if (m_recent.size() >= 20) {
            auto oldest = std::min_element(m_recent.begin(), m_recent.end(),
                [](const ClientInfo& a, const ClientInfo& b) {
                    return a.lastSeenMs < b.lastSeenMs;
                });
            m_recent.erase(oldest);
        }
        ClientInfo info;
        info.ip = ip;
        info.port = port;
        info.online = true;
        info.lastSeenMs = epochMillis();
        m_recent.push_back(info);
    } else {
        it->port = port;
        it->online = true;
        it->lastSeenMs = epochMillis();
    }
    LOGI("Client session added: %s:%d (total: %zu)", ip.c_str(), port, m_sessions.size());
}

void ClientSessionMgr::removeSession(SocketHandle sock)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(sock);
    if (it != m_sessions.end()) {
        closeRecvFile(it->second.get());
        m_sessions.erase(it);
    }
    // One IP may hold several sessions, so the online state is recomputed from the
    // sessions that are left
    for (auto& c : m_recent) {
        c.online = std::any_of(m_sessions.begin(), m_sessions.end(),
            [&c](const std::pair<const SocketHandle, std::unique_ptr<ClientSession>>& pair) {
                return pair.second && pair.second->clientIp == c.ip;
            });
    }
    LOGI("Client session removed (total: %zu)", m_sessions.size());
}

ClientSession* ClientSessionMgr::getSession(SocketHandle sock)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_sessions.find(sock);
    if (it != m_sessions.end()) {
        return it->second.get();
    }
    return nullptr;
}

void ClientSessionMgr::closeAllSockets()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& pair : m_sessions) {
        if (!pair.second) continue;
        // Invalidate first: clientHandler / sendSliceData use active as their run flag,
        // otherwise a big transfer keeps the thread busy until the whole file is out and
        // stopServer cannot wind down
        pair.second->active.store(false);
        if (pair.second->sock != SCADUP_INVALID_SOCKET) {
            // Only shutdown to wake recv(); clientHandler owns the close, so a reused fd is
            // not closed twice
            LOGI("waking client %s:%d (fd=%lld)",
                pair.second->clientIp.c_str(), pair.second->clientPort, (long long)pair.second->sock);
            shutdown(pair.second->sock, SHUT_RDWR);
        }
    }
}

size_t ClientSessionMgr::recentCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_recent.size();
}

// --- FileMsgSocket ---

FileMsgSocket::FileMsgSocket()
    : m_serverSock(SCADUP_INVALID_SOCKET)
    , m_clientSock(SCADUP_INVALID_SOCKET)
    , m_serverRunning(false)
    , m_connected(false)
    , m_backoffEnabled(false)
    , m_serverPort(0)
{
    scadup_socketInit();
}

FileMsgSocket::~FileMsgSocket()
{
    // Stop the discovery listener first (join its thread), then the server, then the client
    cancelDiscovery();
    stopServer();
    disconnect();
    scadup_socketCleanup();
}

void FileMsgSocket::setSavePath(const std::string& path)
{
    std::lock_guard<std::mutex> lock(m_stateMutex);
    m_savePath = path;
}

std::string FileMsgSocket::savePath() const
{
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return m_savePath;
}

void FileMsgSocket::setProgressCallback(ProgressCallback callback)
{
    m_progressCallback.set(std::move(callback));
}

void FileMsgSocket::setPullPathResolver(PullPathResolver resolver)
{
    m_pullPathResolver.set(std::move(resolver));
}

void FileMsgSocket::setDiscoveryCallback(DiscoveryCallback cb)
{
    m_discoveryCallback.set(std::move(cb));
}

/** The IPv4 address of a port; the address part is filled in by the caller */
static struct sockaddr_in makeSockAddr(uint16_t port)
{
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    return addr;
}

/** Creates a TCP socket with the options every connection of this engine needs:
    Nagle off for low-latency sends and, where it exists, no SIGPIPE on a closed peer */
static SocketHandle createStreamSocket()
{
    SocketHandle sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == SCADUP_INVALID_SOCKET) {
        LOGE("socket() failed (%s)", scadup_lastErrorText());
        return SCADUP_INVALID_SOCKET;
    }
    int opt = 1;
    scadup_setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
#ifdef SO_NOSIGPIPE
    scadup_setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &opt, sizeof(opt));
#endif
    return sock;
}

SocketHandle FileMsgSocket::createServerSocket(unsigned short port)
{
    SocketHandle sock = createStreamSocket();
    if (sock == SCADUP_INVALID_SOCKET)
        return SCADUP_INVALID_SOCKET;

    int opt = 1;
    scadup_setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    // accept() needs a bound too: shutdown() does not always wake a blocked accept.
    // On timeout continue, on shutdown exit, so join() cannot hang
    scadup_setRecvTimeout(sock, 1000);

    struct sockaddr_in addr = makeSockAddr(port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        LOGE("bind() failed (%s)", scadup_lastErrorText());
        scadup_close(sock);
        return SCADUP_INVALID_SOCKET;
    }

    if (listen(sock, 5) < 0) {
        LOGE("listen() failed (%s)", scadup_lastErrorText());
        scadup_close(sock);
        return SCADUP_INVALID_SOCKET;
    }

    LOGI("FileMsgSocket server listening on port %d", port);
    return sock;
}

SocketHandle FileMsgSocket::createClientSocket(const std::string& ip, unsigned short port)
{
    // No "connecting to ..." here: the only caller, connectToServer(), already logged it
    SocketHandle sock = createStreamSocket();
    if (sock == SCADUP_INVALID_SOCKET)
        return SCADUP_INVALID_SOCKET;

    // Keepalive to detect broken connections early
    int opt = 1;
    scadup_setsockopt(sock, SOL_SOCKET, SO_KEEPALIVE, &opt, sizeof(opt));

    // Send timeout: send() returns EAGAIN instead of blocking forever when the peer
    // never reads
    scadup_setSendTimeout(sock, SEND_TIMEOUT_SEC * 1000);

    // Receive timeout as a fallback (waiting for CMD_RESPONSE): the recv after poll
    // says readable can still block
    scadup_setRecvTimeout(sock, RECV_RESP_TIMEOUT_MS);

    struct sockaddr_in addr = makeSockAddr(port);

    if (inet_pton(AF_INET, ip.c_str(), &addr.sin_addr) <= 0) {
        // Resolve the host name with getaddrinfo: gethostbyname is deprecated and its
        // hostent points at static memory, so concurrent lookups would interfere
        struct addrinfo hints{};
        struct addrinfo* res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        int ga = getaddrinfo(ip.c_str(), nullptr, &hints, &res);
        if (ga != 0 || res == nullptr) {
            LOGE("getaddrinfo(%s) failed: %s", ip.c_str(), gai_strerror(ga));
            scadup_close(sock);
            return SCADUP_INVALID_SOCKET;
        }
        memcpy(&addr.sin_addr, &((struct sockaddr_in*)res->ai_addr)->sin_addr,
            sizeof(addr.sin_addr));
        freeaddrinfo(res);
    }

    // --- Non-blocking connect with a poll timeout ---
    // A blocking connect hangs for about 75s when the server is unreachable, so
    // O_NONBLOCK plus poll(POLLOUT) bounds the wait
    int origFlags = fcntl(sock, F_GETFL, 0);
    if (origFlags < 0) {
        LOGE("fcntl(F_GETFL) failed (%s)", scadup_lastErrorText());
        scadup_close(sock);
        return SCADUP_INVALID_SOCKET;
    }
    fcntl(sock, F_SETFL, origFlags | O_NONBLOCK);

    int cr = connect(sock, (struct sockaddr*)&addr, sizeof(addr));
    if (cr < 0 && scadup_lastError() != EINPROGRESS && scadup_lastError() != EWOULDBLOCK) {
        LOGE("connect() failed (%s)", scadup_lastErrorText());
        scadup_close(sock);
        return SCADUP_INVALID_SOCKET;
    }

    if (cr < 0) {  // EINPROGRESS - wait for completion or the timeout
        struct pollfd pfd{};
        pfd.fd = sock;
        pfd.events = POLLOUT;
        int pr = poll(&pfd, 1, CONNECT_TIMEOUT_MS);
        if (pr == 0) {
            LOGE("connect() to %s:%u timed out after %d ms", ip.c_str(), port, CONNECT_TIMEOUT_MS);
            scadup_close(sock);
            return SCADUP_INVALID_SOCKET;
        }
        if (pr < 0) {
            LOGE("poll() failed (%s)", scadup_lastErrorText());
            scadup_close(sock);
            return SCADUP_INVALID_SOCKET;
        }
        int sockErr = 0;
        socklen_t soLen = sizeof(sockErr);
        if (scadup_getsockopt(sock, SOL_SOCKET, SO_ERROR, &sockErr, &soLen) < 0 || sockErr != 0) {
            LOGE("connect() failed: SO_ERROR=%d/%s", sockErr, sockErr ? scadup_errorText(sockErr) : "getsockopt error");
            scadup_close(sock);
            return SCADUP_INVALID_SOCKET;
        }
    }

    fcntl(sock, F_SETFL, origFlags);

    LOGI("FileMsgSocket connected to %s:%d", ip.c_str(), port);
    return sock;
}

int FileMsgSocket::startServer(unsigned short port)
{
    LOGI("starting server on port %d ...", port);

    if (m_serverRunning.load()) {
        LOGW("server already running");
        return 0;
    }

    const SocketHandle listener = createServerSocket(port);
    if (listener == SCADUP_INVALID_SOCKET) {
        LOGE("createServerSocket failed on port %u", (unsigned)port);
        return -1;
    }
    m_serverSock = listener;

    m_serverRunning.store(true);
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        m_serverPort = port;
    }

    LOGI("starting accept thread ...");
    m_serverThread = std::thread(&FileMsgSocket::fileServerProcess, this);
    // Broadcast a beacon by default: a peer with the listener open finds this host on
    // its own, nobody has to type an IP
    if (m_discoveryEnabled.load()) {
        startBroadcast();
    }
    LOGI("server started successfully on port %d (fd=%lld)", port, (long long)m_serverSock);
    return 0;
}

void FileMsgSocket::interrupt()
{
    m_serverRunning.store(false);
    m_connected.store(false);

    // The broadcast thread wakes at least every 100ms; only the fd is closed here, no
    // join, so the UI thread does not wait
    stopBroadcastInternal(false);

    // Shut down every client socket to interrupt their blocked recv() and invalidate
    // the sessions
    m_sessionMgr.closeAllSockets();

    const SocketHandle listener = m_serverSock.exchange(SCADUP_INVALID_SOCKET);
    if (listener != SCADUP_INVALID_SOCKET) {
        // shutdown wakes the blocked accept(), close releases the port right away
        shutdown(listener, SHUT_RDWR);
        scadup_close(listener);
    }

    // The client fd is not touched here: disconnect() owns m_clientSock under
    // m_sendMutex, and a shutdown/close from the UI thread would race with it.
    // The background destructor closes the fd under that lock
}

void FileMsgSocket::stopServer()
{
    // Idempotent: interrupt() may already have run on the UI thread
    interrupt();
    stopBroadcastInternal(true);

    if (m_serverThread.joinable()) {
        m_serverThread.join();
    }

    // All clientHandlers must be gone before this object dies, or they would touch a
    // destroyed this. This can take a while, so the caller must not be the UI thread
    {
        std::lock_guard<std::mutex> lock(m_clientThreadMutex);
        for (std::future<void>& f : m_clientFutures) {
            if (!f.valid()) continue;
            if (f.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
                LOGW("stopServer: client task still running after 2s, keep waiting");
                f.wait();
            }
        }
        m_clientFutures.clear();
    }

    LOGI("FileMsgSocket Server Exit");
}

// --- LAN discovery: interface lookup and binding ---

/** Priority of a physical LAN interface for LAN discovery (higher wins).
    Virtual/tunnel interfaces return 0 and are never advertised. */
static int interfacePriority(const std::string& name)
{
    if (name.empty()) return 0;
    // Loopback, mobile data, VPN tunnels and container/bridge style virtual interfaces
    static const char* kSkipPrefixes[] = {
        "lo", "rmnet", "utun", "llw", "docker", "br-", "veth", "tun", "tap",
        "virbr", "dummy", "pgw", "ppp", "wg", "sit", "gre", "ip6tnl", "vcan"
    };
    for (size_t i = 0; i < sizeof(kSkipPrefixes) / sizeof(kSkipPrefixes[0]); ++i) {
        if (name.rfind(kSkipPrefixes[i], 0) == 0) return 0;
    }
    if (name == "wlan0" || name == "en0" || name == "en1") return 4;
    // Predictable Linux names for physical NICs (on Jetson: wlP1p1s0 / enP8p1s0)
    if (name.rfind("wl", 0) == 0 || name.rfind("wlan", 0) == 0) return 3;
    if (name.rfind("en", 0) == 0 || name.rfind("eth", 0) == 0) return 2;
    return 1;
}

std::string FileMsgSocket::resolveLocalIP()
{
    std::string addr;
    int best = 0;
    struct scadup_ifaddrs* ifaddr = nullptr;
    if (scadup_getifaddrs(&ifaddr) != 0) {
        return addr;
    }
    for (struct scadup_ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr) continue;
        if (ifa->ifa_addr->sa_family != AF_INET) continue;
        if ((ifa->ifa_flags & IFF_UP) == 0) continue;
        const int prio = interfacePriority(ifa->ifa_name ? ifa->ifa_name : "");
        if (prio <= best) continue;
        char host[NI_MAXHOST] = { 0 };
        if (getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in), host,
            sizeof(host), nullptr, 0, NI_NUMERICHOST) == 0) {
            addr = host;
            best = prio;
            if (best == 4) break;  // already the highest priority (Android wlan0 / macOS en0)
        }
    }
    scadup_freeifaddrs(ifaddr);
    return addr;
}

void FileMsgSocket::setBindInterface(const std::string& ifname)
{
    std::lock_guard<std::mutex> lock(m_bindMutex);
    m_bindInterface = ifname;
}

std::string FileMsgSocket::bindInterfaceSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_bindMutex);
    return m_bindInterface;
}

std::string FileMsgSocket::resolveBindIP() const
{
    const std::string iface = bindInterfaceSnapshot();
    if (iface.empty()) {
        return resolveLocalIP();
    }
    std::string ip = interfaceIPv4(iface);
    if (ip.empty()) {
        LOGW("bind interface '%s' has no IPv4 address", iface.c_str());
    }
    return ip;
}

std::string FileMsgSocket::interfaceIPv4(const std::string& ifname)
{
    std::string ip;
    struct scadup_ifaddrs* ifaddr = nullptr;
    if (scadup_getifaddrs(&ifaddr) != 0) {
        return ip;
    }
    for (struct scadup_ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if ((ifa->ifa_flags & IFF_UP) == 0) continue;
        if (!ifa->ifa_name || ifname != ifa->ifa_name) continue;
        char host[NI_MAXHOST] = { 0 };
        if (getnameinfo(ifa->ifa_addr, sizeof(struct sockaddr_in), host,
            sizeof(host), nullptr, 0, NI_NUMERICHOST) == 0) {
            ip = host;
            break;
        }
    }
    scadup_freeifaddrs(ifaddr);
    return ip;
}

bool FileMsgSocket::bindSocketToInterface(SocketHandle sock) const
{
    const std::string iface = bindInterfaceSnapshot();
    if (iface.empty()) {
        return true;
    }
#if defined(SO_BINDTODEVICE)
    // On Android this usually needs root; on failure it falls back to binding the
    // source address
    if (scadup_setsockopt(sock, SOL_SOCKET, SO_BINDTODEVICE,
        iface.c_str(), (socklen_t)iface.size()) != 0) {
        LOGW("bindSocket: SO_BINDTODEVICE(%s) failed: %s", iface.c_str(), scadup_lastErrorText());
        return false;
    }
#else
    // Windows has no SO_BINDTODEVICE: the interface is picked by index
    (void)sock;
    unsigned int idx = if_nametoindex(iface.c_str());
    if (idx == 0) {
        LOGW("bindSocket: interface '%s' not found", iface.c_str());
        return false;
    }
#endif
    LOGI("LAN traffic pinned to interface %s", iface.c_str());
    return true;
}

// --- LAN discovery: beacon broadcast ---

void FileMsgSocket::setDiscoveryEnabled(bool enabled)
{
    m_discoveryEnabled.store(enabled);
    // Flipping the switch at runtime starts or stops the thread right away
    if (m_serverRunning.load()) {
        if (enabled) {
            startBroadcast();
        } else {
            stopBroadcast();
        }
    }
}

bool FileMsgSocket::isMulticastIPv4(uint32_t addr)
{
    const uint32_t host = ntohl(addr);
    return (host >= 0xE0000000u && host <= 0xEFFFFFFFu);
}

void FileMsgSocket::setDiscoveryEndpoint(const std::string& address, unsigned short port)
{
    uint32_t addr = (uint32_t)INADDR_BROADCAST;
    if (!address.empty()) {
        struct in_addr parsed {};
        if (inet_pton(AF_INET, address.c_str(), &parsed) != 1) {
            LOGW("setDiscoveryEndpoint: invalid address '%s'", address.c_str());
            return;
        }
        addr = parsed.s_addr;
    }
    m_discoveryAddr.store(addr);
    if (port != 0) {
        m_discoveryPort.store(port);
    }
    LOGI("LAN discovery endpoint set: %s:%u%s", address.empty() ? "255.255.255.255" : address.c_str(),
        (unsigned)m_discoveryPort.load(), isMulticastIPv4(addr) ? " (multicast)" : "");
}

int FileMsgSocket::startBroadcast()
{
    std::lock_guard<std::mutex> lock(m_broadcastMutex);
    if (m_broadcastRunning.load()) {
        return 0;  // already broadcast
    }
    // The previous round may have closed the fd without joining (interrupt ran on the
    // UI thread), so reap it first
    if (m_broadcastThread.joinable()) {
        m_broadcastThread.join();
    }

    m_announceIp = resolveBindIP();
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        m_announcePort = m_serverPort;
    }

    SocketHandle sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock == SCADUP_INVALID_SOCKET) {
        LOGE("startBroadcast: socket() failed (%s)", scadup_lastErrorText());
        return -1;
    }
    int opt = 1;
    scadup_setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &opt, sizeof(opt));
    const uint32_t group = m_discoveryAddr.load();
    if (isMulticastIPv4(group)) {
        unsigned char ttl = 32;
        scadup_setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
        unsigned char loop = 0;   // do not receive our own multicast beacons
        scadup_setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
        const std::string sip = resolveBindIP();
        struct in_addr ifAddr {};
        if (!sip.empty() && inet_pton(AF_INET, sip.c_str(), &ifAddr) == 1) {
            scadup_setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, &ifAddr, sizeof(ifAddr));
        }
    }

    // With a fixed interface: bind the device if possible, then add a source address
    // bind as a fallback
    if (!bindInterfaceSnapshot().empty()) {
        bindSocketToInterface(sock);
        if (!m_announceIp.empty()) {
            struct sockaddr_in src {};
            src.sin_family = AF_INET;
            src.sin_port = 0;
            inet_pton(AF_INET, m_announceIp.c_str(), &src.sin_addr);
            if (bind(sock, (struct sockaddr*)&src, sizeof(src)) != 0) {
                LOGW("startBroadcast: bind source %s failed: %s",
                    m_announceIp.c_str(), scadup_lastErrorText());
            }
        }
    }
    m_broadcastSock.store(sock);
    m_broadcastRunning.store(true);

    m_broadcastThread = std::thread(&FileMsgSocket::broadcastLoop, this);
    LOGI("LAN discovery beacon started: udp/%u (%s), advertising tcp/%u (%s)",
        (unsigned)m_discoveryPort.load(),
        isMulticastIPv4(m_discoveryAddr.load()) ? DISCOVERY_MULTICAST_ADDR : "broadcast",
        (unsigned)m_announcePort,
        m_announceIp.empty() ? "no local IP" : m_announceIp.c_str());
    return 0;
}

void FileMsgSocket::stopBroadcast()
{
    stopBroadcastInternal(true);
}

void FileMsgSocket::stopBroadcastInternal(bool joinThread)
{
    std::lock_guard<std::mutex> lock(m_broadcastMutex);
    const bool wasRunning = m_broadcastRunning.exchange(false);
    const SocketHandle fd = m_broadcastSock.exchange(SCADUP_INVALID_SOCKET);
    if (fd != SCADUP_INVALID_SOCKET) {
        scadup_close(fd);
    }
    // Even when this round's flag is already cleared, joinThread must reap the thread
    // or its destructor terminates
    if (joinThread && m_broadcastThread.joinable()) {
        m_broadcastThread.join();
        if (wasRunning) {
            LOGI("LAN discovery beacon has stopped");
        }
    }
}

void FileMsgSocket::broadcastLoop()
{
    struct sockaddr_in dest {};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(m_discoveryPort.load());
    dest.sin_addr.s_addr = m_discoveryAddr.load();
    // Multicast endpoint keeps a 255.255.255.255 fallback, same as Mac/Transfer
    const bool alsoBroadcast = isMulticastIPv4(dest.sin_addr.s_addr);

    // Subnet broadcast (x.y.z.255): many routers and ROMs drop 255.255.255.255, so
    // send both
    struct sockaddr_in subnet {};
    subnet.sin_family = AF_INET;
    subnet.sin_port = htons(m_discoveryPort.load());
    bool hasSubnet = false;
    {
        struct in_addr local {};
        if (!m_announceIp.empty() && inet_pton(AF_INET, m_announceIp.c_str(), &local) == 1) {
            // Derive the subnet broadcast address from a /24: LANs are /24 in practice
            subnet.sin_addr.s_addr = htonl((ntohl(local.s_addr) & 0xFFFFFF00u) | 0xFFu);
            hasSubnet = true;
        }
    }

    // The beacon text is fixed while broadcasting, so build it once:
    // "<MAGIC> <version> <tcpPort>\n"
    char beacon[128];
    int len = snprintf(beacon, sizeof(beacon), "%s %d %u\n",
        DISCOVERY_MAGIC, (int)PROTOCOL_VERSION, (unsigned)m_announcePort);
    if (len < 0) len = 0;
    if (len > (int)sizeof(beacon) - 1) len = (int)sizeof(beacon) - 1;
    const std::string payload(beacon, (size_t)len);

    // Send a few rounds right away: when both ends start at the same time there is no
    // need to wait for a full period
    int burst = 3;
    while (m_broadcastRunning.load()) {
        const SocketHandle fd = m_broadcastSock.load();
        if (fd == SCADUP_INVALID_SOCKET) break;
        if (sendto(fd, payload.c_str(), payload.size(), 0,
            (struct sockaddr*)&dest, sizeof(dest)) < 0) {
            LOGD("broadcast sendto(primary endpoint) failed: %s", scadup_lastErrorText());
        }
        if (alsoBroadcast) {
            struct sockaddr_in bcast = dest;
            bcast.sin_addr.s_addr = INADDR_BROADCAST;
            if (sendto(fd, payload.c_str(), payload.size(), 0,
                (struct sockaddr*)&bcast, sizeof(bcast)) < 0) {
                LOGD("broadcast sendto(255.255.255.255) failed: %s", scadup_lastErrorText());
            }
        }
        if (hasSubnet && sendto(fd, payload.c_str(), payload.size(), 0,
            (struct sockaddr*)&subnet, sizeof(subnet)) < 0) {
            LOGD("broadcast sendto(subnet) failed: %s", scadup_lastErrorText());
        }

        if (burst > 0) {
            --burst;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
            continue;
        }
        // Sleep in slices so stopBroadcast() can return promptly
        for (int waited = 0; waited < DISCOVERY_INTERVAL_MS && m_broadcastRunning.load();
            waited += 100) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

// --- LAN discovery: peer beacon listener ---

int FileMsgSocket::startDiscovery()
{
    std::lock_guard<std::mutex> lock(m_discoveryLifecycleMutex);
    if (m_discoveryRunning.exchange(true)) {
        return 0;
    }
    {
        std::lock_guard<std::mutex> peersLock(m_discoveredPeersMutex);
        m_discoveredPeers.clear();
    }

    // Bind synchronously so the caller learns whether the listener came up
    SocketHandle sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock == SCADUP_INVALID_SOCKET) {
        LOGE("startDiscovery: socket() failed (%s)", scadup_lastErrorText());
        m_discoveryRunning.store(false);
        return -1;
    }
    int opt = 1;
    scadup_setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_REUSEPORT
    scadup_setsockopt(sock, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif
    // Wake up on a timeout as well: even if scadup_close() cannot wake recvfrom, the
    // stop flag is still seen
    scadup_setRecvTimeout(sock, 500);
    bindSocketToInterface(sock);

    const unsigned short udpPort = m_discoveryPort.load();
    const uint32_t group = m_discoveryAddr.load();
    const bool multicast = isMulticastIPv4(group);
    struct sockaddr_in addr = makeSockAddr(udpPort);
    addr.sin_addr.s_addr = (group == (uint32_t)INADDR_BROADCAST || multicast)
        ? INADDR_ANY : group;
    if (bind(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        LOGE("startDiscovery: bind() udp/%u failed (%s)",
            (unsigned)udpPort, scadup_lastErrorText());
        scadup_close(sock);
        m_discoveryRunning.store(false);
        return -1;
    }
    if (multicast) {
        struct ip_mreq mreq {};
        mreq.imr_multiaddr.s_addr = group;
        const std::string ifIp = resolveBindIP();
        if (ifIp.empty() || inet_pton(AF_INET, ifIp.c_str(), &mreq.imr_interface) != 1) {
            mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        }
        if (scadup_setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0) {
            LOGE("startDiscovery: IP_ADD_MEMBERSHIP failed (%s)", scadup_lastErrorText());
            scadup_close(sock);
            m_discoveryRunning.store(false);
            return -1;
        }
    }
    m_discoverySock.store(sock);

    m_discoveryThread = std::thread(&FileMsgSocket::discoveryLoop, this);
    LOGI("LAN discovery listener started on udp/%u (%s)", (unsigned)udpPort,
        multicast ? "multicast" : "broadcast");
    return 0;
}

void FileMsgSocket::cancelDiscovery()
{
    std::lock_guard<std::mutex> lock(m_discoveryLifecycleMutex);
    if (!m_discoveryRunning.exchange(false)) {
        return;
    }
    // Closing the socket wakes recvfrom and the loop exits
    const SocketHandle fd = m_discoverySock.exchange(SCADUP_INVALID_SOCKET);
    if (fd != SCADUP_INVALID_SOCKET) {
        scadup_close(fd);
    }
    if (m_discoveryThread.joinable()) {
        m_discoveryThread.join();
    }
    LOGI("LAN discovery listener stopped");
}

std::vector<std::pair<std::string, unsigned short>> FileMsgSocket::discoveredPeers() const
{
    std::lock_guard<std::mutex> lock(m_discoveredPeersMutex);
    return m_discoveredPeers;
}

void FileMsgSocket::discoveryLoop()
{
    const SocketHandle sock = m_discoverySock.load();
    if (sock == SCADUP_INVALID_SOCKET) {
        m_discoveryRunning.store(false);
        return;
    }

    // The local address filters out our own beacons (they appear when the same host
    // runs both the server and the listener)
    unsigned short serverPort = 0;
    std::string announceIp;
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        serverPort = m_serverPort;
    }
    {
        std::lock_guard<std::mutex> bcLock(m_broadcastMutex);
        announceIp = m_announceIp;
    }
    const std::string selfIp = announceIp.empty() ? resolveLocalIP() : announceIp;

    // Reply throttling: this thread is exclusive, at most one reply per peer every 5s,
    // so the two ends cannot storm each other
    std::map<std::string, uint64_t> replyTimes;
    std::string replyPayload;
    if (serverPort != 0) {
        char reply[128];
        int len = snprintf(reply, sizeof(reply), "%s %d %u\n",
            DISCOVERY_MAGIC, (int)PROTOCOL_VERSION, (unsigned)serverPort);
        if (len > 0) {
            replyPayload.assign(reply, (size_t)std::min<int>(len, (int)sizeof(reply) - 1));
        }
    }

    char buf[512];
    while (m_discoveryRunning.load()) {
        struct sockaddr_in from {};
        socklen_t fromLen = sizeof(from);
        ssize_t n = recvfrom(sock, buf, sizeof(buf) - 1, 0,
            (struct sockaddr*)&from, &fromLen);
        if (n <= 0) {
            if (scadup_lastError() == EINTR || scadup_lastError() == EAGAIN || scadup_lastError() == EWOULDBLOCK) continue;  // timeout tick
            break;  // the socket was closed (cancelDiscovery) or an error occurred
        }
        buf[n] = '\0';

        // The source IP of the beacon is the most reliable peer address
        char sip[INET_ADDRSTRLEN] = { 0 };
        inet_ntop(AF_INET, &from.sin_addr, sip, sizeof(sip));

        // Parse "<MAGIC> <version> <tcpPort>", tolerating a trailing newline
        std::string msg(buf);
        while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) {
            msg.pop_back();
        }
        std::istringstream iss(msg);
        std::string magic;
        int version = 0;
        unsigned port = 0;
        if (!(iss >> magic >> version >> port) || magic != DISCOVERY_MAGIC) {
            continue;  // not our beacon protocol, ignore it
        }
        if (version != PROTOCOL_VERSION) continue;  // a different version does not interoperate
        if (port == 0 || port > 65535) continue;
        if (!selfIp.empty() && selfIp == sip) continue;  // our own beacon, not a peer

        {
            std::lock_guard<std::mutex> peersLock(m_discoveredPeersMutex);
            bool known = false;
            for (auto& peer : m_discoveredPeers) {
                if (peer.first == sip) {
                    peer.second = (unsigned short)port;
                    known = true;
                    break;
                }
            }
            if (!known) {
                constexpr size_t kMaxDiscoveredPeers = 64;
                if (m_discoveredPeers.size() >= kMaxDiscoveredPeers) {
                    m_discoveredPeers.erase(m_discoveredPeers.begin());
                }
                m_discoveredPeers.emplace_back(sip, (unsigned short)port);
            }
        }
        if (m_discoveryCallback) {
            m_discoveryCallback(sip, port);
        }

        // Answer with a unicast beacon (the peer identifies us by source IP and cannot
        // tell the two apart), so discovery takes one round trip
        if (replyPayload.empty() || !m_serverRunning.load() || !m_broadcastRunning.load()) {
            continue;
        }
        const std::string key = std::string(sip) + ":" + std::to_string(port);
        const uint64_t nowMs = epochMillis();
        auto it = replyTimes.find(key);
        if (it != replyTimes.end() && nowMs < it->second + 5000) continue;
        replyTimes[key] = nowMs;
        if (sendto(sock, replyPayload.c_str(), replyPayload.size(), 0,
            (struct sockaddr*)&from, fromLen) < 0) {
            LOGD("discovery reply to %s failed: %s", key.c_str(), scadup_lastErrorText());
        }
    }

    // Clear the flag even on an exceptional exit, or a later startDiscovery() believes
    // it is still listening
    m_discoveryRunning.store(false);
    if (m_discoverySock.exchange(SCADUP_INVALID_SOCKET) == sock) {
        scadup_close(sock);
    }
}

int FileMsgSocket::connectToServer(const std::string& ip, unsigned short port)
{
    LOGI("connecting to %s:%d ...", ip.c_str(), port);

    if (m_connected.load()) {
        LOGI("already connected, disconnecting first");
        disconnect();
    }

    const SocketHandle clientSock = createClientSocket(ip, port);
    if (clientSock == SCADUP_INVALID_SOCKET) {
        LOGE("createClientSocket failed for %s:%u", ip.c_str(), (unsigned)port);
        return -1;
    }
    m_clientSock = clientSock;

    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_serverIp = ip;
        m_serverPort = port;
    }
    m_connectionGen.fetch_add(1);
    m_connected.store(true);

    // Client mode needs no background receive thread: postLocalFile handles the
    // response synchronously
    LOGI("connected successfully to %s:%d (fd=%lld)", ip.c_str(), port, (long long)m_clientSock);
    return 0;
}

void FileMsgSocket::disconnect()
{
    m_connected.store(false);

    // Close the fd under the send lock: wait for the running sendAll so a reused fd
    // cannot carry the previous round's data
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        m_connectionGen.fetch_add(1);
        if (m_clientSock != SCADUP_INVALID_SOCKET) {
            std::string host;
            unsigned short port = 0;
            {
                std::lock_guard<std::mutex> stateLock(m_stateMutex);
                host = m_serverIp;
                port = m_serverPort;
            }
            LOGI("disconnect: closing connection to %s:%d (fd=%lld)",
                host.c_str(), port, (long long)m_clientSock);
            shutdown(m_clientSock, SHUT_RDWR);
            scadup_close(m_clientSock);
            m_clientSock = SCADUP_INVALID_SOCKET;
        }
    }

    LOGI("FileMsgSocket disconnected");
}

void FileMsgSocket::cancelTransfer()
{
    std::shared_ptr<std::atomic<bool>> flag;
    {
        std::lock_guard<std::mutex> lock(m_cancelMutex);
        flag = m_activeCancel.lock();
    }
    if (flag) {
        flag->store(true);
        LOGI("cancel requested — takes effect at next chunk boundary");
    } else {
        LOGW("cancel requested but no active client transfer");
    }
}

std::shared_ptr<std::atomic<bool>> FileMsgSocket::beginTransfer()
{
    auto flag = std::make_shared<std::atomic<bool>>(false);
    std::lock_guard<std::mutex> lock(m_cancelMutex);
    m_activeCancel = flag;
    return flag;
}

void FileMsgSocket::setBackoffEnabled(bool enabled)
{
    m_backoffEnabled.store(enabled);
    LOGI("ENOTCONN backoff %s", enabled ? "enabled" : "disabled");
}

int FileMsgSocket::deletePartialFile(const std::string& fileName)
{
    if (fileName.empty()) {
        LOGE("deletePartialFile: empty fileName");
        return -1;
    }
    if (!m_connected.load()) {
        LOGE("deletePartialFile: not connected");
        return -2;
    }

    // header and filename must leave under the lock, in order (the server parses them
    // in that order)
    FileHeader header{};
    fillHeader(header, CMD_DELETE);
    header.fileNameLen = (uint32_t)fileName.size();

    FileHeader netHeader = toNet(header);
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        if (sendAll(m_clientSock, &netHeader, sizeof(netHeader)) < 0 ||
            sendAll(m_clientSock, fileName.c_str(), fileName.size()) < 0) {
            LOGE("sendAll(delete request) failed (%s)", scadup_lastErrorText());
            return -3;
        }
    }
    LOGI("deletePartialFile: requested deletion of \"%s\" on peer", fileName.c_str());
    return 0;
}

void FileMsgSocket::fileServerProcess()
{
    struct sockaddr_in clientAddr {};
    socklen_t addrLen = sizeof(clientAddr);

    while (m_serverRunning.load()) {
        addrLen = sizeof(clientAddr);
        SocketHandle clientSock = accept(m_serverSock, (struct sockaddr*)&clientAddr, &addrLen);
        if (clientSock == SCADUP_INVALID_SOCKET) {
            if (!m_serverRunning.load()) break;  // stopping, normal exit
            // The listening socket has a 1s SO_RCVTIMEO: an idle timeout is not an error, keep
            // listening
            if (scadup_lastError() == EAGAIN || scadup_lastError() == EWOULDBLOCK || scadup_lastError() == EINTR) continue;
            LOGE("accept() failed (%s)", scadup_lastErrorText());
            break;
        }

        char ipStr[INET_ADDRSTRLEN];
        unsigned short clientPort = ntohs(clientAddr.sin_port);
        inet_ntop(AF_INET, &clientAddr.sin_addr, ipStr, sizeof(ipStr));

        // Drop connections that die on arrival: recv on such an fd only reports EOF /
        // ENOTCONN. Peek one byte with a non-blocking MSG_PEEK: it does not consume what
        // already arrived, and EAGAIN on an idle connection is normal
        int probeFlags = fcntl(clientSock, F_GETFL, 0);
        if (probeFlags >= 0) {
            fcntl(clientSock, F_SETFL, probeFlags | O_NONBLOCK);
        }
        char probeByte = 0;
        ssize_t probe = recv(clientSock, &probeByte, 1, MSG_PEEK);
        int probeErrno = scadup_lastError();  // must be snapshotted before the flags are restored, later syscalls overwrite the error code
        if (probeFlags >= 0) {
            fcntl(clientSock, F_SETFL, probeFlags);
        }
        if (probe == 0) {
            LOGW("client %s:%d already closed (EOF) — dropping fd=%lld", ipStr, clientPort, (long long)clientSock);
            scadup_close(clientSock);
            continue;
        }
        if (probe < 0 && probeErrno != EAGAIN && probeErrno != EWOULDBLOCK && probeErrno != EINTR) {
            LOGW("client %s:%d dead on arrival (errno=%d/%s) — dropping fd=%lld",
                ipStr, clientPort, probeErrno, scadup_errorText(probeErrno), (long long)clientSock);
            scadup_close(clientSock);
            continue;
        }

        LOGI("FileMsgSocket client connected from %s:%d", ipStr, clientPort);

        // Disable Nagle so small responses such as this go out immediately
        int opt = 1;
        scadup_setsockopt(clientSock, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
#ifdef SO_NOSIGPIPE
        scadup_setsockopt(clientSock, SOL_SOCKET, SO_NOSIGPIPE, &opt, sizeof(opt));
#endif
        // Same here: give the connected socket a send timeout too
        scadup_setSendTimeout(clientSock, SEND_TIMEOUT_SEC * 1000);
        // Receive timeout as a fallback: the recv after poll says readable can still
        // block; on stop the fd is already shut down
        scadup_setRecvTimeout(clientSock, 2000);

        std::lock_guard<std::mutex> lock(m_clientThreadMutex);
        // Reap finished tasks first, otherwise a long run piles up thread objects here
        m_clientFutures.erase(
            std::remove_if(m_clientFutures.begin(), m_clientFutures.end(),
                [](std::future<void>& f) {
                    return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
                }),
            m_clientFutures.end());
        m_clientFutures.push_back(std::async(std::launch::async,
            &FileMsgSocket::clientHandler, this, clientSock, std::string(ipStr), clientPort));
    }
}

bool FileMsgSocket::readPeerFileName(SocketHandle sock, const FileHeader& header,
                                      const std::string& statusPrefix, std::string& out)
{
    // The file name length must be validated: a client can forge a 4GB fileNameLen,
    // and building a std::string of that size exhausts memory (DoS)
    if (header.fileNameLen == 0 || header.fileNameLen > MAX_FILE_NAME_LEN) {
        LOGE("%s invalid fileNameLen=%u (max %u) — closing",
            statusPrefix.c_str(), header.fileNameLen, MAX_FILE_NAME_LEN);
        return false;
    }
    std::string fileName(header.fileNameLen, '\0');
    const int r = recvAll(sock, &fileName[0], header.fileNameLen, RECV_POLL_TIMEOUT_MS,
        &m_serverRunning);
    if (r <= 0) {
        if (r == 0)
            LOGI("%s client disconnected while reading filename", statusPrefix.c_str());
        else
            LOGE("%s recv filename timeout — protocol desync, closing", statusPrefix.c_str());
        return false;
    }
    out = std::move(fileName);
    return true;
}

void FileMsgSocket::clientHandler(SocketHandle sock, const std::string& clientIp, unsigned short clientPort)
{
    LOGI("clientHandler START fd=%lld from %s:%u", (long long)sock, clientIp.c_str(), clientPort);

    // Make sure the socket is in blocking mode: recvAll is poll plus a blocking recv,
    // and an fd that inherited O_NONBLOCK would return EAGAIN at once, which looks
    // like a peer timeout
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0) {
        LOGE("clientHandler fd=%lld fcntl(F_GETFL) failed (%s) — fd invalid, exiting",
            (long long)sock, scadup_lastErrorText());
        scadup_close(sock);
        return;
    }
    if (flags & O_NONBLOCK) {
        LOGW("clientHandler fd=%lld was O_NONBLOCK, forcing blocking mode", (long long)sock);
        fcntl(sock, F_SETFL, flags & ~O_NONBLOCK);
    }

    m_sessionMgr.addSession(sock, clientIp, clientPort);
    ClientSession* session = m_sessionMgr.getSession(sock);
    if (!session) {
        scadup_close(sock);
        return;
    }

    if (m_progressCallback) {
        m_progressCallback(0, 0, "Client connected from " + clientIp + ":" + std::to_string(clientPort),
            FILE_EVT_CONNECTED);
    }

    std::string statusPrefix = "[" + clientIp + ":" + std::to_string(clientPort) + "] ";

    // --- ENOTCONN / EBADF: the peer aborted or sent RST, the link is dead and a
    //     retry will not heal it ---
    // By default give it a short grace period and then declare it dead; the
    // exponential backoff holds the thread for a long time and stays optional
    // (same as Mac/Transfer)
    static constexpr int ENOTCONN_RETRY_MAX = 3;
    static constexpr int ENOTCONN_RETRY_DELAY_US = 20000;  // fixed 20ms grace period
    static constexpr int BACKOFF_RETRY_MAX = 16;
    static constexpr int BACKOFF_BASE_DELAY_US = 10000;  // starts at 10ms and doubles every time
    int errRetries = 0;
    int lastLoggedPct = -1;  // progress log steps in 1% increments
    int lastProgressPct = -1;  // progress callback steps in 1% increments, so the UI is not refreshed per chunk
    auto lastSpeedTime = std::chrono::steady_clock::now();
    uint64_t lastSpeedBytes = 0;

    while (m_serverRunning.load() && session->active.load()) {
        FileHeader header{};
        int ret = recvAll(sock, &header, sizeof(header), RECV_POLL_TIMEOUT_MS, &m_serverRunning);
        if (ret <= 0) {
            if (ret == -3) {
                LOGI("%s stopping (server stopped)", statusPrefix.c_str());
                break;
            }
            if (ret == -1) {
                // An idle connection reaches this every 5s and loops back to check m_serverRunning
                errRetries = 0;
                continue;
            }
            if (ret == -2) {
                const bool backoff = m_backoffEnabled.load();
                const int retryMax = backoff ? BACKOFF_RETRY_MAX : ENOTCONN_RETRY_MAX;
                if (errRetries < retryMax) {
                    ++errRetries;
                    long delayUs = backoff
                        ? (long)(BACKOFF_BASE_DELAY_US * (1LL << (errRetries - 1)))
                        : (long)ENOTCONN_RETRY_DELAY_US;
                    LOGW("%s recv header ENOTCONN/EBADF, retry %d/%d after %ldus (backoff=%d)",
                        statusPrefix.c_str(), errRetries, retryMax, delayUs, (int)backoff);
                    // tv_nsec must stay below 1e9, so the whole seconds go to tv_sec
                    scadup_sleepUs(delayUs);
                    continue;
                }
                LOGW("%s recv header ENOTCONN persists after %d retries — peer aborted, closing (fd=%lld)",
                    statusPrefix.c_str(), retryMax, (long long)sock);
                break;
            }
            if (ret == 0) {
                LOGI("%s client disconnected (EOF/POLLHUP)", statusPrefix.c_str());
            } else {
                LOGW("%s recv header failed(%d) — retries exhausted", statusPrefix.c_str(), ret);
            }
            break;
        }
        errRetries = 0;  // read data again, reset the backoff counter

        // The header arrives in network order, convert it back to host order first
        headerToHost(header);

        if (memcmp(header.magic, kProtocolMagic, sizeof(kProtocolMagic)) != 0) {
            LOGE("%s invalid magic number: 0x%08x, expect 0x%08x, client disconnected", statusPrefix.c_str(), *(uint32_t*)header.magic, *(uint32_t*)kProtocolMagic);
            break;
        }
        if (header.version != PROTOCOL_VERSION) {
            LOGE("%s invalid protocol version %u, expect %u — closing",
                statusPrefix.c_str(), (unsigned)header.version, (unsigned)PROTOCOL_VERSION);
            break;
        }

        // Logging every CMD_DATA chunk would flood the log, so progress is printed in
        // 1% steps inside the branch
        if (header.cmd != CMD_DATA) {
            LOGI("%s Received command: %d", statusPrefix.c_str(), header.cmd);
        }
        switch (header.cmd) {
        case CMD_REQUEST: {
            std::string fileName;
            if (!readPeerFileName(sock, header, statusPrefix, fileName)) {
                session->active.store(false);
                break;
            }

            // The name comes from the peer, strip the path parts before writing it
            // (path traversal)
            std::string safeName = sanitizeFileName(fileName);
            LOGI("%s FileMsgSocket incoming request: %s (%llu bytes)",
                statusPrefix.c_str(), safeName.c_str(), (unsigned long long)header.fileSize);

            // --- pull mode: serve a local file back to the requesting peer ---
            if (header.event == FILE_EVT_REQUEST_PULL) {
                // safeName has already been stripped of path components; only look in savePath (inbox)
                std::string filePath = normalizeDir(savePath()) + safeName;

                FileHeader resp{ };
                fillHeader(resp, CMD_RESPONSE);
                struct stat st {};
                bool found = stat(filePath.c_str(), &st) == 0 && S_ISREG(st.st_mode);
                if (!found) {
                    // Fallback: ask the caller (e.g. Java public downloads) for a path
                    std::string resolved = m_pullPathResolver.resolve(safeName);
                    if (!resolved.empty()) {
                        struct stat resolvedSt {};
                        if (stat(resolved.c_str(), &resolvedSt) == 0 && S_ISREG(resolvedSt.st_mode)) {
                            filePath = resolved;
                            st = resolvedSt;
                            found = true;
                            LOGI("%s pull fallback resolved: %s -> %s",
                                statusPrefix.c_str(), safeName.c_str(), filePath.c_str());
                        }
                    }
                }
                if (!found) {
                    LOGW("%s pull request rejected: %s not found (fd=%lld)",
                        statusPrefix.c_str(), safeName.c_str(), (long long)sock);
                    // Reject without RESP_ACCEPT (legacy peers treat fileSize=0 as rejection)
                    if (sendHeader(sock, resp) < 0) {
                        LOGE("%s sendHeader(pull reject) failed — closing", statusPrefix.c_str());
                        session->active.store(false);
                    }
                    break;
                }

                resp.event = RESP_ACCEPT;   // accept: fileSize may be 0 for an empty file
                resp.fileSize = (uint64_t)st.st_size;
                if (sendHeader(sock, resp) < 0) {
                    LOGE("%s sendHeader(pull accept) failed — closing", statusPrefix.c_str());
                    session->active.store(false);
                    break;
                }

                LOGI("%s serving pull request: %s (%llu bytes)", statusPrefix.c_str(),
                    filePath.c_str(), (unsigned long long)st.st_size);
                // No cancel flag: this side must not consume the client's own cancel request
                sendSliceData(sock, filePath, (uint64_t)st.st_size, session->active,
                    nullptr, 0);
                break;
            }

            // --- push mode: the peer pushes a file to us ---
            session->pendingFileName = safeName;
            session->pendingFileSize = header.fileSize;
            session->transSize = 0;
            m_transferTotal.store(header.fileSize);
            m_transferCurrent.store(0);
            lastLoggedPct = -1;  // a new file starts counting from 0%
            lastSpeedTime = std::chrono::steady_clock::now();
            lastSpeedBytes = 0;

            FileHeader response{};
            fillHeader(response, CMD_RESPONSE);
            response.fileSize = header.fileSize;
            if (sendHeader(sock, response) < 0) {
                LOGE("%s sendHeader(response) failed (%s)", statusPrefix.c_str(), scadup_lastErrorText());
                session->active.store(false);
                break;
            }

            if (m_progressCallback) {
                m_progressCallback(0, header.fileSize, statusPrefix + "Receiving: " + safeName,
                    FILE_EVT_RECEIVE_START);
            }
            break;
        }
        case CMD_DATA: {
            // Validate the chunk length before writing it out, so a forged length cannot make
            // us allocate a GB sized buffer; some Mac/Transfer versions leave fileSize at 0
            // in the DATA header, and 0 means "not provided"
            if (header.chunkSize == 0 || header.chunkSize > MAX_CHUNK_SIZE
                || header.currentChunk >= header.chunkCount
                || (header.fileSize != 0 && header.fileSize != session->pendingFileSize)
                || session->pendingFileName.empty()) {
                LOGE("%s invalid chunk meta: chunk %u/%u size=%u fileSize=%llu — closing",
                    statusPrefix.c_str(), header.currentChunk, header.chunkCount,
                    header.chunkSize, (unsigned long long)header.fileSize);
                session->active.store(false);
                break;
            }

            // Size the chunk from the remaining bytes: for an empty file the % would spread
            // the chunks evenly, and an out-of-range offset would corrupt the file
            uint64_t offset = (uint64_t)header.currentChunk * header.chunkSize;

            // An offset that does not match the bytes received means a protocol desync,
            // writing on would corrupt the file, so drop the peer
            if (offset != session->transSize) {
                LOGE("%s chunk out of order before open: chunk %u offset=%llu but received %llu — closing",
                    statusPrefix.c_str(), header.currentChunk, (unsigned long long)offset,
                    (unsigned long long)session->transSize);
                session->active.store(false);
                break;
            }

            // A new file starts here
            if (header.currentChunk == 0)
                closeRecvFile(session);

            if (!session->recvFile.is_open()) {
                // Keep the original name and append -1/-2 on a clash, so the peer can still
                // find the file by its original name
                std::string filePath = uniqueSavePath(savePath(), session->pendingFileName);

                session->recvFile.open(filePath, std::ios::binary | std::ios::trunc);
                if (!session->recvFile.is_open()) {
                    // The chunk data is still in the socket, so looping on would parse it as the
                    // next header
                    LOGE("%s failed to open file %s — closing session",
                        statusPrefix.c_str(), filePath.c_str());
                    session->active.store(false);
                    break;
                }
                session->currentFilePath = filePath;  // handed back to the UI when the transfer completes
                LOGI("%s receiving: %s", statusPrefix.c_str(), filePath.c_str());
            }

            const uint64_t totalSize = session->pendingFileSize;
            uint64_t remain = (totalSize > offset) ? (totalSize - offset) : 0;
            uint32_t dataSize = (remain > header.chunkSize) ? header.chunkSize : (uint32_t)remain;

            if (dataSize > 0) {
                if (session->chunkBuf.size() < dataSize) {
                    session->chunkBuf.resize(dataSize);
                }
                int r = recvAll(sock, session->chunkBuf.data(), dataSize, RECV_POLL_TIMEOUT_MS, &m_serverRunning);
                if (r <= 0) {
                    if (r == 0) {
                        LOGI("%s client disconnected while receiving data (chunk %u/%u)",
                            statusPrefix.c_str(), header.currentChunk, header.chunkCount);
                    } else {
                        LOGE("%s recv data failed", statusPrefix.c_str());
                    }
                    closeRecvFile(session);
                    session->active.store(false);
                    break;
                }

                session->recvFile.write(session->chunkBuf.data(), r);
                if (!session->recvFile.good()) {
                    // Not aborting on a full disk or IO error would report a corrupted file as a
                    // successful transfer
                    LOGE("%s file write failed (disk full?) — closing", statusPrefix.c_str());
                    closeRecvFile(session);
                    session->active.store(false);
                    break;
                }
                // Abort and delete the partial file on a CRC mismatch, so corrupted data
                // is never reported as a successful transfer
                uint32_t expectCrc = getChunkCrc(header);
                if (expectCrc != 0) {
                    uint32_t actualCrc = calcCrc32(0, session->chunkBuf.data(), (size_t)r);
                    if (actualCrc != expectCrc) {
                        LOGE("%s chunk %u/%u CRC mismatch (expect=%08x actual=%08x) — aborting",
                            statusPrefix.c_str(), header.currentChunk, header.chunkCount,
                            expectCrc, actualCrc);
                        closeRecvFile(session);
                        if (!session->currentFilePath.empty()) {
                            std::remove(session->currentFilePath.c_str());
                            session->currentFilePath.clear();
                        }
                        if (m_progressCallback) {
                            m_progressCallback(session->transSize, totalSize,
                                statusPrefix + "Data corrupted (CRC mismatch)",
                                FILE_EVT_TRANSFER_CANCELLED);
                        }
                        session->active.store(false);
                        break;
                    }
                }
                session->transSize += r;
                m_transferCurrent.store(session->transSize);

                // Log every 1% step instead of every chunk
                if (totalSize > 0) {
                    int pct = (int)(session->transSize * 100 / totalSize);
                    if (pct != lastLoggedPct) {
                        auto now = std::chrono::steady_clock::now();
                        double sec = std::chrono::duration<double>(now - lastSpeedTime).count();
                        double mbps = sec > 0.001
                            ? (double)(session->transSize - lastSpeedBytes) / sec / (1024.0 * 1024.0)
                            : 0.0;
                        LOGI("%s receiving: %d%% (%llu/%llu bytes, %.1f MB/s)",
                            statusPrefix.c_str(), pct,
                            (unsigned long long)session->transSize,
                            (unsigned long long)totalSize, mbps);
                        lastLoggedPct = pct;
                        lastSpeedTime = now;
                        lastSpeedBytes = session->transSize;
                    }
                }
            }

            if (m_progressCallback && session->transSize > 0) {
                int pct = totalSize > 0
                    ? (int)(session->transSize * 100 / totalSize) : 100;
                if (pct != lastProgressPct || session->transSize == totalSize) {
                    lastProgressPct = pct;
                    m_progressCallback(session->transSize, totalSize,
                        statusPrefix + "Receiving...", FILE_EVT_NONE);
                }
            }
            break;
        }
        case CMD_COMPLETE: {
            LOGI("%s FileMsgSocket complete: %llu bytes",
                statusPrefix.c_str(), (unsigned long long)header.transSize);

            // Without a REQUEST or with a byte count that does not match, success must not
            // be reported, or a partial file is handed to the caller as complete.
            // Mac/Transfer may leave transSize/fileSize at 0, which means "not provided"
            if (session->pendingFileName.empty()
                || (header.transSize != 0 && header.transSize != session->transSize)
                || (header.fileSize != 0 && header.fileSize != session->transSize)) {
                LOGE("%s invalid COMPLETE: received %llu bytes, header says %llu (fileSize=%llu) — discarding",
                    statusPrefix.c_str(), (unsigned long long)session->transSize,
                    (unsigned long long)header.transSize, (unsigned long long)header.fileSize);
                closeRecvFile(session);
                if (!session->currentFilePath.empty()) {
                    std::remove(session->currentFilePath.c_str());
                    session->currentFilePath.clear();
                }
                session->active.store(false);
                break;
            }

            closeRecvFile(session);
            m_transferCurrent.store(session->transSize);
            m_transferTotal.store(session->transSize);

            if (m_progressCallback) {
                // Carry the real path after "|": the name has a timestamp suffix, so a path
                // the caller builds from the original name does not exist
                std::string status = statusPrefix + "Transfer complete!";
                if (!session->currentFilePath.empty()) {
                    status += "|" + session->currentFilePath;
                }
                m_progressCallback(session->transSize, session->transSize, status,
                    FILE_EVT_TRANSFER_COMPLETE);
            }
            session->currentFilePath.clear();
            session->pendingFileName.clear();
            session->pendingFileSize = 0;
            session->transSize = 0;
            lastProgressPct = -1;
            break;
        }
        case CMD_CANCEL: {
            LOGI("%s FileMsgSocket cancelled", statusPrefix.c_str());

            closeRecvFile(session);

            // Record the partial file so the peer's CMD_DELETE can remove exactly it
            struct stat st {};
            if (!session->currentFilePath.empty() &&
                stat(session->currentFilePath.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                std::lock_guard<std::mutex> lock(m_partialMutex);
                m_cancelledPartials[session->pendingFileName] = session->currentFilePath;
            }

            if (m_progressCallback) {
                // Report the bytes actually received: reporting 0 would reset the UI progress bar
                m_progressCallback(session->transSize, session->pendingFileSize,
                    statusPrefix + "Transfer cancelled", FILE_EVT_TRANSFER_CANCELLED);
            }
            session->pendingFileName.clear();
            session->pendingFileSize = 0;
            session->transSize = 0;
            session->currentFilePath.clear();
            lastProgressPct = -1;
            break;
        }
        case CMD_DELETE: {
            std::string fileName;
            if (!readPeerFileName(sock, header, statusPrefix, fileName)) {
                session->active.store(false);
                break;
            }
            std::string safeName = sanitizeFileName(fileName);

            // Only delete paths recorded on CMD_CANCEL, ignore an unknown original name
            std::string partial;
            {
                std::lock_guard<std::mutex> lock(m_partialMutex);
                auto it = m_cancelledPartials.find(safeName);
                if (it != m_cancelledPartials.end()) {
                    partial = it->second;
                    m_cancelledPartials.erase(it);
                }
            }
            struct stat st {};
            if (partial.empty() || stat(partial.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                LOGW("%s delete request: no partial file recorded for \"%s\"",
                    statusPrefix.c_str(), safeName.c_str());
                if (m_progressCallback) {
                    m_progressCallback(0, 0, statusPrefix + "Partial not found: " + safeName,
                        FILE_EVT_NONE);
                }
                break;
            }
            if (remove(partial.c_str()) != 0) {
                LOGE("%s remove(%s) failed: %s", statusPrefix.c_str(), partial.c_str(), scadup_errnoText());
                if (m_progressCallback) {
                    m_progressCallback(0, 0, statusPrefix + "Partial delete failed: " + safeName,
                        FILE_EVT_NONE);
                }
                break;
            }
            LOGI("%s deleted partial file: %s (%llu bytes)", statusPrefix.c_str(),
                partial.c_str(), (unsigned long long)st.st_size);
            if (m_progressCallback) {
                m_progressCallback(0, 0, statusPrefix + "Partial deleted: " + safeName,
                    FILE_EVT_NONE);
            }
            break;
        }
        case CMD_RESPONSE:
            // Server should never receive CMD_RESPONSE — protocol violation
            LOGW("%s unexpected CMD_RESPONSE", statusPrefix.c_str());
            break;
        default:
            LOGW("%s unknown command 0x%04x", statusPrefix.c_str(), header.cmd);
            break;
        }
    }

    closeRecvFile(session);
    session->active.store(false);
    scadup_close(sock);
    m_sessionMgr.removeSession(sock);
    LOGI("%s client disconnected", statusPrefix.c_str());

    if (m_progressCallback) {
        m_progressCallback(0, 0, "Client disconnected: " + clientIp + ":" + std::to_string(clientPort),
            FILE_EVT_DISCONNECTED);
    }
}

int FileMsgSocket::sendHeader(SocketHandle sock, const FileHeader& header)
{
    // On the wire the header is in network order; in memory it stays in host order,
    // which makes logging and comparing easier
    FileHeader net = header;
    headerToNet(net);
    return sendHeader(sock, &net, sizeof(net));
}

int FileMsgSocket::sendHeader(SocketHandle sock, const FileHeader& header, uint64_t connectionGen)
{
    FileHeader net = header;
    headerToNet(net);
    std::lock_guard<std::mutex> lock(m_sendMutex);
    if (m_connectionGen.load() != connectionGen) {
        LOGE("sendHeader: connection changed before send");
        return -1;
    }
    if (sendAll(sock, &net, sizeof(net)) < 0) {
        LOGE("sendHeader() failed (%s)", scadup_lastErrorText());
        return -1;
    }
    return 0;
}

int FileMsgSocket::sendHeader(SocketHandle sock, const void* data, size_t len)
{
    std::lock_guard<std::mutex> lock(m_sendMutex);
    if (sendAll(sock, data, len) < 0) {
        LOGE("sendAll() failed (%s)", scadup_lastErrorText());
        return -1;
    }
    return 0;
}

int FileMsgSocket::recvHeader(SocketHandle sock, FileHeader& header)
{
    int ret = recvAll(sock, &header, sizeof(header), RECV_RESP_TIMEOUT_MS);
    if (ret > 0) {
        headerToHost(header);
        return 0;
    }
    return -1;
}

int FileMsgSocket::sendSliceData(SocketHandle sock, const std::string& filePath, uint64_t fileSize,
                                const std::atomic<bool>& runFlag,
                                const std::shared_ptr<std::atomic<bool>>& cancelFlag,
                                uint64_t connectionGen)
{
    std::ifstream file(filePath, std::ios::binary);
    if (!file.is_open()) {
        LOGE("ifstream::open() failed: %s", filePath.c_str());
        return -1;
    }

    uint32_t chunkSize = MAX_CHUNK_SIZE;
    // An empty file still sends one chunk: with chunkCount=0 the server never sees a
    // CMD_DATA and would not create the file
    uint32_t chunkCount = (fileSize == 0) ? 1
                        : (uint32_t)((fileSize + chunkSize - 1) / chunkSize);
    uint64_t totalSent = 0;
    m_transferTotal.store(fileSize);
    m_transferCurrent.store(0);
    int lastPct = -1;  // deduplicates the progress callback
    auto lastSpeedTime = std::chrono::steady_clock::now();
    uint64_t lastSpeedBytes = 0;
    bool cancelled = false;
    int ret = 0;
    std::vector<char> buffer;
    if (fileSize > 0) {
        buffer.resize(chunkSize);  // reused across chunks, so each one is not allocated and zeroed again
    }

    for (uint32_t i = 0; i < chunkCount && runFlag.load(); ++i) {
        // The cancel takes effect at a chunk boundary: send CMD_CANCEL so the peer stops
        // receiving and records the partial file
        if (cancelFlag && cancelFlag->exchange(false)) {
            cancelled = true;
            break;
        }

        FileHeader header{};
        fillHeader(header, CMD_DATA);
        header.fileSize = fileSize;
        header.chunkSize = chunkSize;
        header.chunkCount = chunkCount;
        header.currentChunk = i;
        header.transSize = totalSent;

        // Size the chunk from the remaining bytes (same as the server); an empty file
        // sends the header only
        std::streamsize bytesRead = 0;
        if (fileSize > 0) {
            uint64_t remain = fileSize - (uint64_t)i * chunkSize;
            uint32_t dataSize = (remain > chunkSize) ? chunkSize : (uint32_t)remain;
            file.read(buffer.data(), dataSize);
            bytesRead = file.gcount();
            // A short read fails the peer's offset check (partial file), so treat it as an
            // error instead of silently sending less
            if (bytesRead != (std::streamsize)dataSize) {
                LOGE("read %lld/%u bytes at chunk %u/%u — aborting",
                    (long long)bytesRead, dataSize, i, chunkCount);
                ret = -3;
                break;
            }
        }

        // Every chunk carries its CRC32; 0 means no data (empty file), so no check
        setChunkCrc(header, bytesRead > 0
            ? calcCrc32(0, buffer.data(), static_cast<size_t>(bytesRead)) : 0);

        // Header and data must leave in the same critical section, otherwise a concurrent
        // command in between is read by the peer as file data
        FileHeader netHeader = toNet(header);
        {
            std::lock_guard<std::mutex> lock(m_sendMutex);
            if (connectionGen != 0 && m_connectionGen.load() != connectionGen) {
                LOGE("sendAll: connection changed at chunk %u/%u", i, chunkCount);
                ret = -3;
                break;
            }
            if (sendAll(sock, &netHeader, sizeof(netHeader)) < 0
                || (bytesRead > 0 && sendAll(sock, buffer.data(), bytesRead) < 0)) {
                LOGE("sendAll() failed at chunk %u/%u", i, chunkCount);
                ret = -3;
                break;
            }
        }

        totalSent += (uint64_t)bytesRead;
        m_transferCurrent.store(totalSent);

        // Progress callback (pushed on every 1% change, deduplicated to not flood the
        // message queue) plus a speed log
        if (m_progressCallback) {
            int pct = fileSize > 0 ? (int)(totalSent * 100 / fileSize) : 100;
            if (pct != lastPct) {
                auto now = std::chrono::steady_clock::now();
                double sec = std::chrono::duration<double>(now - lastSpeedTime).count();
                double mbps = sec > 0.001
                    ? (double)(totalSent - lastSpeedBytes) / sec / (1024.0 * 1024.0) : 0.0;
                LOGI("sendSliceData: %d%% (%llu/%llu bytes, %.1f MB/s)", pct,
                    (unsigned long long)totalSent, (unsigned long long)fileSize, mbps);
                m_progressCallback(totalSent, fileSize, "Sending...", FILE_EVT_NONE);
                lastPct = pct;
                lastSpeedTime = now;
                lastSpeedBytes = totalSent;
            }
        }
    }

    file.close();

    // A cleared runFlag (disconnect or exit) ends the loop early, and COMPLETE must
    // not be sent then
    if (ret == 0 && totalSent != fileSize) {
        LOGE("sendSliceData: short send %llu/%llu bytes — not sending COMPLETE",
            (unsigned long long)totalSent, (unsigned long long)fileSize);
        ret = -4;
    }

    if (cancelled) {
        FileHeader cancel{};
        fillHeader(cancel, CMD_CANCEL);
        cancel.fileSize = fileSize;
        cancel.transSize = totalSent;
        cancel.event = FILE_EVT_TRANSFER_CANCELLED;
        sendHeader(sock, cancel, connectionGen);  // best effort: the peer may already be gone
        if (m_progressCallback) {
            m_progressCallback(totalSent, fileSize, "Send cancelled", FILE_EVT_TRANSFER_CANCELLED);
        }
        LOGI("sendSliceData: cancelled at %llu/%llu bytes",
            (unsigned long long)totalSent, (unsigned long long)fileSize);
        return -2;
    }
    if (ret < 0) return ret;  // the send failed: do not send COMPLETE, the peer would take the partial file for a success

    FileHeader complete{};
    fillHeader(complete, CMD_COMPLETE);
    complete.fileSize = fileSize;
    complete.transSize = totalSent;
    complete.event = FILE_EVT_TRANSFER_COMPLETE;
    if (sendHeader(sock, complete, connectionGen) < 0) {
        LOGE("sendHeader(COMPLETE) failed (%s)", scadup_lastErrorText());
    }

    if (m_progressCallback) {
        m_progressCallback(totalSent, fileSize, "Send complete!", FILE_EVT_TRANSFER_COMPLETE);
    }

    LOGI("FileMsgSocket sent complete: %llu bytes", (unsigned long long)totalSent);
    return 0;
}

int FileMsgSocket::postLocalFile(const std::string& filePath)
{
    std::lock_guard<std::mutex> transferLock(m_transferMutex);
    SocketHandle sock = SCADUP_INVALID_SOCKET;
    uint64_t connectionGen = 0;
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        sock = m_clientSock;
        connectionGen = m_connectionGen.load();
        if (sock == SCADUP_INVALID_SOCKET || !m_connected.load()) {
            LOGE("server not connected");
            m_connected.store(false);
            return -1;
        }
    }
    // One cancel flag per transfer; postLocalFile is serialized, so a cancel cannot
    // hit the wrong transfer
    auto cancelFlag = beginTransfer();

    // --- Health check before sending ---
    // Use a snapshot fd plus a generation check, so a fd that disconnect() closed and
    // that the OS reused is not written to by mistake
    {
        struct pollfd pfd;
        pfd.fd = sock;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 0);
        // poll for POLLHUP/POLLERR to detect an explicit disconnect
        if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR))) {
            LOGE("postLocalFile: socket already broken (poll=%s), disconnecting",
                (pfd.revents & POLLHUP) ? "POLLHUP" : "POLLERR");
            m_connected.store(false);
            return -1;
        }
        // poll returning 0 can miss a disconnect that has not propagated yet, so SO_ERROR
        // is the fallback
        int soErr = 0;
        socklen_t soLen = sizeof(soErr);
        if (scadup_getsockopt(sock, SOL_SOCKET, SO_ERROR, &soErr, &soLen) == 0 && soErr != 0) {
            LOGE("postLocalFile: socket broken SO_ERROR=%d/%s, disconnecting",
                soErr, scadup_errorText(soErr));
            m_connected.store(false);
            return -1;
        }
    }

    struct stat st {};
    if (stat(filePath.c_str(), &st) != 0) {
        LOGE("stat(%s) failed (%s)", filePath.c_str(), scadup_errnoText());
        return -2;
    }
    if (!S_ISREG(st.st_mode)) {
        LOGE("not a regular file: %s", filePath.c_str());
        return -2;
    }

    uint64_t fileSize = st.st_size;

    size_t pos = filePath.find_last_of("/\\");
    std::string fileName = (pos != std::string::npos) ? filePath.substr(pos + 1) : filePath;
    LOGI("sending file: [%s] size=%llu bytes", fileName.c_str(), (unsigned long long)fileSize);

    FileHeader header{};
    fillHeader(header, CMD_REQUEST);
    header.fileNameLen = (uint32_t)fileName.size();
    header.fileSize = fileSize;
    header.chunkSize = MAX_CHUNK_SIZE;
    // Same as sendSliceData: an empty file still sends one CMD_DATA chunk
    header.chunkCount = (fileSize == 0)
        ? 1 : (uint32_t)((fileSize + MAX_CHUNK_SIZE - 1) / MAX_CHUNK_SIZE);

    // --- Atomic header + filename send ---
    // Two separate sendHeader calls release the mutex in between, and the server may
    // read the filename right after the header, before the data arrives, which
    // desyncs the protocol. One locked send of both removes the race.
    FileHeader netHeader = toNet(header);
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        if (m_connectionGen.load() != connectionGen) {
            LOGE("postLocalFile: connection changed before request");
            return -1;
        }
        if (sendAll(sock, &netHeader, sizeof(netHeader)) < 0) {
            LOGE("sendAll(header) failed (%s)", scadup_lastErrorText());
            return -5;
        }
        if (sendAll(sock, fileName.c_str(), fileName.size()) < 0) {
            LOGE("sendAll(filename) failed (%s)", scadup_lastErrorText());
            return -6;
        }
    }

    FileHeader response{};
    if (recvHeader(sock, response) < 0 || response.cmd != CMD_RESPONSE) {
        LOGE("recvHeader: no response from server");
        return -3;
    }
    if (response.version != PROTOCOL_VERSION) {
        LOGE("server response protocol version %u, expect %u — aborting",
            (unsigned)response.version, (unsigned)PROTOCOL_VERSION);
        return -8;
    }
    // The accept response from Mac/Transfer may not echo fileSize, so only check it
    // when it is not 0
    if (response.fileSize != 0 && response.fileSize != fileSize) {
        LOGE("server response fileSize=%llu, expected %llu — aborting",
            (unsigned long long)response.fileSize, (unsigned long long)fileSize);
        return -7;
    }

    if (m_progressCallback) {
        // SEND_START bypasses the JNI throttle: NONE progress during a fast transfer would
        // be swallowed and the progress bar would never show
        m_progressCallback(0, fileSize, "Transfer accepted", FILE_EVT_SEND_START);
    }

    return sendSliceData(sock, filePath, fileSize, m_connected, cancelFlag, connectionGen);
}

int FileMsgSocket::requestFile(const std::string& ip, unsigned short port,
    const std::string& fileName)
{
    if (fileName.empty()) {
        LOGE("requestFile: empty fileName");
        return -1;
    }
    std::lock_guard<std::mutex> transferLock(m_transferMutex);
    auto cancelFlag = beginTransfer();

    int ret = connectToServer(ip, port);
    if (ret < 0) return ret;
    const SocketHandle sock = m_clientSock;
    const uint64_t connectionGen = m_connectionGen.load();

    // Pull request: FILE_EVT_REQUEST_PULL marks the mode, fileSize=0 carries no data
    FileHeader header{ };
    fillHeader(header, CMD_REQUEST);
    header.event = FILE_EVT_REQUEST_PULL;
    header.fileNameLen = (uint32_t)fileName.size();

    FileHeader netHeader = toNet(header);
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        if (m_connectionGen.load() != connectionGen) return -2;
        if (sendAll(sock, &netHeader, sizeof(netHeader)) < 0) {
            LOGE("sendAll(header) failed (%s)", scadup_lastErrorText());
            return -2;
        }
        if (sendAll(sock, fileName.c_str(), fileName.size()) < 0) {
            LOGE("sendAll(filename) failed (%s)", scadup_lastErrorText());
            return -3;
        }
    }

    FileHeader response{ };
    if (recvHeader(sock, response) < 0 || response.cmd != CMD_RESPONSE) {
        LOGE("recvHeader: no response from server");
        return -4;
    }
    // RESP_ACCEPT means accepted (fileSize may be 0 for an empty file);
    // older peers that do not set the flag use fileSize > 0
    if (response.event != RESP_ACCEPT && response.fileSize == 0) {
        LOGE("pull request rejected by server: %s (not found or not a regular file)",
            fileName.c_str());
        return -5;
    }

    if (m_progressCallback) {
        m_progressCallback(0, response.fileSize, "Pulling: " + fileName, FILE_EVT_RECEIVE_START);
    }
    return receivePullData(sock, fileName, response.fileSize, cancelFlag, connectionGen);
}

// Pull receive loop: mirrors the server's CMD_DATA semantics (order / CRC / write checks)
int FileMsgSocket::receivePullData(SocketHandle sock, const std::string& fileName,
    uint64_t fileSize,
    const std::shared_ptr<std::atomic<bool>>& cancelFlag,
    uint64_t connectionGen)
{
    std::string filePath = uniqueSavePath(savePath(), fileName);
    std::ofstream out(filePath, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        LOGE("receivePullData: failed to open file %s", filePath.c_str());
        return -1;
    }
    LOGI("receivePullData: saving to %s", filePath.c_str());

    uint64_t received = 0;
    m_transferTotal.store(fileSize);
    m_transferCurrent.store(0);
    int lastPct = -1;
    int lastProgressPct = -1;
    auto lastSpeedTime = std::chrono::steady_clock::now();
    uint64_t lastSpeedBytes = 0;
    std::vector<char> buf;
    bool sawComplete = false;

    while (m_connected.load()) {
        // Local cancel: stop writing, the caller decides whether to disconnect
        if (cancelFlag && cancelFlag->exchange(false)) {
            out.close();
            if (m_progressCallback) {
                m_progressCallback(received, fileSize, "Pull cancelled",
                    FILE_EVT_TRANSFER_CANCELLED);
            }
            LOGI("receivePullData: cancelled at %llu/%llu bytes",
                (unsigned long long)received, (unsigned long long)fileSize);
            return -8;
        }
        if (m_connectionGen.load() != connectionGen) {
            LOGE("receivePullData: connection changed — aborting");
            out.close();
            return -2;
        }

        FileHeader header{ };
        int ret = recvAll(sock, &header, sizeof(header), RECV_POLL_TIMEOUT_MS, &m_connected);
        if (ret <= 0) {
            LOGW("receivePullData: recv header failed (ret=%d) — aborting", ret);
            out.close();
            return -2;
        }
        headerToHost(header);

        if (memcmp(header.magic, kProtocolMagic, sizeof(kProtocolMagic)) != 0) {
            LOGE("receivePullData: invalid magic 0x%08x — aborting", *(uint32_t*)header.magic);
            out.close();
            return -3;
        }
        if (header.cmd == CMD_COMPLETE) {
            sawComplete = true;
            break;
        }
        if (header.cmd == CMD_CANCEL) {
            out.close();
            if (m_progressCallback) {
                m_progressCallback(received, fileSize, "Pull cancelled by peer",
                    FILE_EVT_TRANSFER_CANCELLED);
            }
            LOGI("receivePullData: cancelled by peer at %llu/%llu bytes",
                (unsigned long long)received, (unsigned long long)fileSize);
            return -8;
        }
        if (header.cmd != CMD_DATA) {
            LOGE("receivePullData: unexpected cmd %u — aborting", header.cmd);
            out.close();
            return -3;
        }
        // Some Mac/Transfer versions leave fileSize at 0 in DATA headers
        if (header.chunkSize == 0 || header.chunkSize > MAX_CHUNK_SIZE
            || header.currentChunk >= header.chunkCount
            || (header.fileSize != 0 && header.fileSize != fileSize)) {
            LOGE("receivePullData: invalid chunk meta: chunk %u/%u size=%u fileSize=%llu",
                header.currentChunk, header.chunkCount, header.chunkSize,
                (unsigned long long)header.fileSize);
            out.close();
            return -4;
        }

        uint64_t offset = (uint64_t)header.currentChunk * header.chunkSize;
        if (offset != received) {
            LOGE("receivePullData: chunk out of order: chunk %u offset=%llu but received %llu",
                header.currentChunk, (unsigned long long)offset, (unsigned long long)received);
            out.close();
            return -5;
        }

        uint64_t remain = (fileSize > offset) ? (fileSize - offset) : 0;
        uint32_t dataSize = (remain > header.chunkSize) ? header.chunkSize : (uint32_t)remain;
        if (dataSize == 0) continue;

        if (buf.size() < dataSize) buf.resize(dataSize);
        ret = recvAll(sock, buf.data(), dataSize, RECV_POLL_TIMEOUT_MS, &m_connected);
        if (ret <= 0) {
            LOGE("receivePullData: recv data failed (ret=%d)", ret);
            out.close();
            return -6;
        }
        uint32_t expectCrc = getChunkCrc(header);
        if (expectCrc != 0) {
            uint32_t actualCrc = calcCrc32(0, buf.data(), (size_t)ret);
            if (actualCrc != expectCrc) {
                LOGE("receivePullData: chunk %u/%u CRC mismatch (expect=%08x actual=%08x)",
                    header.currentChunk, header.chunkCount, expectCrc, actualCrc);
                out.close();
                std::remove(filePath.c_str());
                if (m_progressCallback) {
                    m_progressCallback(received, fileSize,
                        "Data corrupted (CRC mismatch)", FILE_EVT_TRANSFER_CANCELLED);
                }
                return -10;
            }
        }
        out.write(buf.data(), ret);
        if (!out.good()) {
            LOGE("receivePullData: file write failed (disk full?) — aborting");
            out.close();
            return -7;
        }
        received += (uint64_t)ret;
        m_transferCurrent.store(received);

        int pct = fileSize > 0 ? (int)(received * 100 / fileSize) : 100;
        if (m_progressCallback && (pct != lastProgressPct || received == fileSize)) {
            lastProgressPct = pct;
            m_progressCallback(received, fileSize, "Pulling: " + fileName, FILE_EVT_NONE);
        }
        if (pct != lastPct) {
            auto now = std::chrono::steady_clock::now();
            double sec = std::chrono::duration<double>(now - lastSpeedTime).count();
            double mbps = sec > 0.001
                ? (double)(received - lastSpeedBytes) / sec / (1024.0 * 1024.0) : 0.0;
            LOGI("receivePullData: %d%% (%llu/%llu bytes, %.1f MB/s)", pct,
                (unsigned long long)received, (unsigned long long)fileSize, mbps);
            lastPct = pct;
            lastSpeedTime = now;
            lastSpeedBytes = received;
        }
    }

    out.close();

    // A disconnect clears m_connected and ends the loop; never treat a partial as success
    if (!sawComplete || received != fileSize) {
        LOGE("receivePullData: incomplete (%llu/%llu bytes, complete=%d) — removing partial %s",
            (unsigned long long)received, (unsigned long long)fileSize,
            (int)sawComplete, filePath.c_str());
        std::remove(filePath.c_str());
        return -9;
    }

    if (m_progressCallback) {
        // "|" carries the real path on disk, so the caller can move it to public downloads
        m_progressCallback(fileSize, fileSize, "Pull complete!|" + filePath,
            FILE_EVT_TRANSFER_COMPLETE);
    }
    LOGI("receivePullData: complete: %llu bytes -> %s",
        (unsigned long long)received, filePath.c_str());
    return 0;
}

