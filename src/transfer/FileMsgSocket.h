//
// Created by Shenyrion on 2025.
//

#ifndef SCADUP_FILEMSG_H
#define SCADUP_FILEMSG_H

#include "SocketCompat.h"

#include <string>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <mutex>
#include <atomic>
#include <functional>
#include <fstream>
#include <memory>
#include <map>
#include <vector>
#include <utility>
#include <future>

#ifndef LOG_TAG
#define LOG_TAG "FileMsgSocket"
#endif

#include <utils/logging.h>

// The version lives in the 3rd magic byte: peers with a different version are rejected at the magic check
static constexpr uint8_t PROTOCOL_VERSION = 1;
static constexpr uint8_t kProtocolMagic[4] = { 'F', 'T', 0xF0 + PROTOCOL_VERSION, 0x00 };

// File transfer protocol header (64 bytes), big endian (network byte order)
// Aligned field by field with MyAutomatic/LinxSrvc/Mac/Transfer's TransferEngine.h,
// otherwise the two ends cannot talk. The event code takes over reserved[0] (byte 39)
// and crc32 takes bytes 40-43 with 0 meaning "skip the check". The two must not overlap.
#pragma pack(push, 1)
struct FileHeader {
    uint8_t  magic[4];      // magic: 'F','T',0xF0+version,0x00
    uint8_t  version;       // protocol version
    uint16_t cmd;           // command: 1=request, 2=response, 3=data, 4=complete, 5=cancel, 6=delete partial
    uint32_t fileNameLen;   // length of the file name
    uint64_t fileSize;      // total size of the file
    uint32_t chunkSize;     // size of one chunk
    uint32_t chunkCount;    // total number of chunks
    uint32_t currentChunk;  // index of the current chunk
    uint64_t transSize;     // bytes transferred so far
    uint8_t  event;         // event code FILE_EVT_* (byte 39)
    uint32_t crc32;         // per-chunk CRC32 (bytes 40-43), network byte order, 0 = skip
    uint8_t  reserved[20];  // reserved, padding the header to 64 bytes
};
#pragma pack(pop)

// The header must be exactly 64 bytes: changing a field breaks the build here, so the
// two ends can never disagree on the header length
static_assert(sizeof(FileHeader) == 64, "FileHeader must be exactly 64 bytes");
static_assert(offsetof(FileHeader, event) == 39, "event must stay at byte 39");
static_assert(offsetof(FileHeader, crc32) == 40, "CRC32 field must stay at byte 40");

// One to one with Mac/Transfer's FT_EVT_*; the UI reads the event code, not the status string
static constexpr uint8_t FILE_EVT_NONE = 0;  // routine progress update
static constexpr uint8_t FILE_EVT_CONNECTED = 1;
static constexpr uint8_t FILE_EVT_DISCONNECTED = 2;
static constexpr uint8_t FILE_EVT_RECEIVE_START = 3;  // a new transfer request arrived
static constexpr uint8_t FILE_EVT_TRANSFER_COMPLETE = 4;
static constexpr uint8_t FILE_EVT_TRANSFER_CANCELLED = 5;
static constexpr uint8_t FILE_EVT_REQUEST_PULL = 6;  // CMD_REQUEST asks the peer to serve a file
static constexpr uint8_t FILE_EVT_SEND_START = 7;    // the peer accepted our send, the stream starts now

// CMD_RESPONSE.event: accept a pull (fileSize may be 0 for an empty file)
static constexpr uint8_t RESP_ACCEPT = 1;

// Transfer progress callback: event is a FILE_EVT_*, NONE means a plain progress refresh
using ProgressCallback = std::function<void(uint64_t current, uint64_t total,
                                            const std::string& status, uint8_t event)>;

// Pull fallback: when the inbox has no matching file, ask the caller to resolve a public path
using PullPathResolver = std::function<std::string(const std::string&)>;

// Beacon callback: invoked when a peer is seen via UDP 8801
using DiscoveryCallback = std::function<void(const std::string& ip, unsigned short port)>;

// shared_ptr snapshot, so replacing the callback cannot destroy it while a worker calls it
class ThreadSafeProgressCallback {
public:
    void set(ProgressCallback cb)
    {
        auto next = cb ? std::make_shared<ProgressCallback>(std::move(cb)) : nullptr;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cb = std::move(next);
    }
    explicit operator bool() const { return static_cast<bool>(snapshot()); }
    void operator()(uint64_t current, uint64_t total,
                    const std::string& status, uint8_t event) const
    {
        auto cb = snapshot();
        if (cb && *cb) (*cb)(current, total, status, event);
    }

private:
    std::shared_ptr<ProgressCallback> snapshot() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_cb;
    }
    mutable std::mutex m_mutex;
    std::shared_ptr<ProgressCallback> m_cb;
};

// Same shared_ptr snapshot for the pull path resolver
class ThreadSafePullResolver {
public:
    void set(PullPathResolver cb)
    {
        auto next = cb ? std::make_shared<PullPathResolver>(std::move(cb)) : nullptr;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cb = std::move(next);
    }
    std::string resolve(const std::string& name) const
    {
        std::shared_ptr<PullPathResolver> cb;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            cb = m_cb;
        }
        return (cb && *cb) ? (*cb)(name) : std::string();
    }

private:
    mutable std::mutex m_mutex;
    std::shared_ptr<PullPathResolver> m_cb;
};

// Shared_ptr snapshot for the discovery beacon callback
class ThreadSafeDiscoveryCallback {
public:
    explicit operator bool() const { return static_cast<bool>(snapshot()); }
    void set(DiscoveryCallback cb)
    {
        auto next = cb ? std::make_shared<DiscoveryCallback>(std::move(cb)) : nullptr;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cb = std::move(next);
    }
    void operator()(const std::string& ip, unsigned short port) const
    {
        auto cb = snapshot();
        if (cb && *cb) (*cb)(ip, port);
    }

private:
    std::shared_ptr<DiscoveryCallback> snapshot() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_cb;
    }
    mutable std::mutex m_mutex;
    std::shared_ptr<DiscoveryCallback> m_cb;
};

// Client session: the receive state of one client
struct ClientSession {
    SocketHandle sock;
    std::string clientIp;
    unsigned short clientPort;
    std::ofstream recvFile;       // stream the received file is written to
    std::string pendingFileName;  // file name of the transfer being received
    uint64_t pendingFileSize;     // size of the file being received
    uint64_t transSize;           // bytes transferred so far
    std::atomic<bool> active;     // whether the session is still alive
    std::string currentFilePath;  // full path the file was actually written to (handed back to the UI)
    std::vector<char> chunkBuf;   // chunk buffer, reused across chunks so each one is not allocated again

    ClientSession() : sock(SCADUP_INVALID_SOCKET), clientPort(0), pendingFileSize(0), transSize(0), active(false) {}
};

// Device snapshot: the last connection is kept after a short-lived link drops, so the
// device list of the UI stays stable
struct ClientInfo {
    std::string ip;
    unsigned short port = 0;
    bool online = false;
    uint64_t lastSeenMs = 0;
    // File being received and its progress; an empty file means idle
    std::string transferringFile;
    uint64_t transferredBytes = 0;
    uint64_t totalBytes = 0;
};

// Client session management
class ClientSessionMgr {
public:
    void addSession(SocketHandle sock, const std::string& ip, unsigned short port);
    void removeSession(SocketHandle sock);
    ClientSession* getSession(SocketHandle sock);
    void closeAllSockets();
    // Number of recent device records (online and recently offline)
    size_t recentCount() const;

private:
    std::map<SocketHandle, std::unique_ptr<ClientSession>> m_sessions;
    std::vector<ClientInfo> m_recent;
    mutable std::mutex m_mutex;
};

class FileMsgSocket {
public:
    static constexpr uint16_t CMD_REQUEST = 1;   // request a file transfer
    static constexpr uint16_t CMD_RESPONSE = 2;  // response (accept or reject)
    static constexpr uint16_t CMD_DATA = 3;      // data chunk
    static constexpr uint16_t CMD_COMPLETE = 4;  // transfer complete
    static constexpr uint16_t CMD_CANCEL = 5;    // transfer cancelled
    static constexpr uint16_t CMD_DELETE = 6;    // delete the partial file a cancelled transfer left on the peer

    // 256KB: 64KB chunks cap the throughput at one RTT per chunk, same as Mac/Transfer
    static constexpr uint32_t MAX_CHUNK_SIZE = 256 * 1024;
    static constexpr uint16_t DEFAULT_PORT = 8800;

    // LAN discovery: the fixed UDP port carries only the beacons, which advertise the TCP transfer port
    static constexpr uint16_t DISCOVERY_PORT = 8801;
    // The interval is a local choice (the wire format does not change): 1s instead of
    // 3s, so Wi-Fi power saving does not make it feel slow
    static constexpr int DISCOVERY_INTERVAL_MS = 1000;
    static constexpr const char* DISCOVERY_MAGIC = "FTF-DISCOVER";
    // Mac/Transfer's default LAN discovery multicast group; broadcast is kept as a fallback
    static constexpr const char* DISCOVERY_MULTICAST_ADDR = "239.255.88.1";

    static constexpr int CONNECT_TIMEOUT_MS = 3000;      // connect timeout of the client
    static constexpr int RECV_POLL_TIMEOUT_MS = 5000;    // server poll timeout (keeps a Nagle/RTT delay from timing out the file name read)
    static constexpr int RECV_RESP_TIMEOUT_MS = 5000;    // timeout of the client while waiting for the response
    static constexpr int SEND_TIMEOUT_SEC = 30;          // send timeout, so a peer that never reads cannot block forever
    static constexpr uint32_t MAX_FILE_NAME_LEN = 1024;  // file name length limit (a forged length must not trigger a huge allocation)

    FileMsgSocket();
    ~FileMsgSocket();

    // Server mode
    int startServer(unsigned short port = DEFAULT_PORT);
    /** Fast interrupt: only sets the stop flag, shuts the fd down and invalidates the
     *  sessions; no join, no waiting for tasks. Safe on the UI thread, the background
     *  destructor does the real thread cleanup in stopServer(). */
    void interrupt();
    void stopServer();

    // LAN discovery: startServer starts the beacon on its own, exposed here so the UI can toggle it
    int startBroadcast();
    void stopBroadcast();
    void setDiscoveryEnabled(bool enabled);
    // Discovery endpoint for beacons and the listener: empty = broadcast, 224.x-239.x = multicast
    // (broadcast fallback included), any other IPv4 = unicast. Port 0 keeps the current port.
    void setDiscoveryEndpoint(const std::string& address, unsigned short port = DISCOVERY_PORT);
    // Pin broadcast/listen to a given interface ("wlan0"/"eth0"); empty means auto
    void setBindInterface(const std::string& ifname);
    // Primary LAN IPv4 (Wi-Fi/Ethernet); returns "" on failure
    static std::string resolveLocalIP();
    // Listen for peer beacons; query the snapshot through discoveredPeers(),
    // or receive every beacon through the optional callback
    int startDiscovery();
    void setDiscoveryCallback(DiscoveryCallback cb);
    std::vector<std::pair<std::string, unsigned short>> discoveredPeers() const;
    void cancelDiscovery();
    bool isBroadcasting() const { return m_broadcastRunning.load(); }
    bool isDiscoveryEnabled() const { return m_discoveryEnabled.load(); }
    bool isDiscoveryRunning() const { return m_discoveryRunning.load(); }

    // Client mode
    int connectToServer(const std::string& ip, unsigned short port);
    void disconnect();

    // Cancel the running transfer at the next chunk boundary; the sender sends
    // CMD_CANCEL so the peer records the partial file
    void cancelTransfer();

    // Ask the peer to delete the partial file left by a cancelled transfer (matched
    // by the original name, the peer only deletes paths it has recorded)
    int deletePartialFile(const std::string& fileName);

    // File receiving
    void setSavePath(const std::string& path);
    void setProgressCallback(ProgressCallback callback);
    void setPullPathResolver(PullPathResolver resolver);

    // ENOTCONN retry policy: true = exponential backoff (16 tries, 10ms doubling);
    // false = 3 fixed 20ms retries
    void setBackoffEnabled(bool enabled);

    // File sending
    int postLocalFile(const std::string& filePath);
    // Pull: connect to the peer and fetch a file by name (blocks until done)
    int requestFile(const std::string& ip, unsigned short port, const std::string& fileName);

    // State queries
    bool isConnected() const { return m_connected.load(); }
    bool isServerRunning() const { return m_serverRunning.load(); }
    uint64_t transferCurrent() const { return m_transferCurrent.load(); }
    uint64_t transferTotal() const { return m_transferTotal.load(); }
    // Devices seen recently (online and recently offline), not the number of live sessions
    int getClientCount() const { return (int)m_sessionMgr.recentCount(); }

private:
    SocketHandle createServerSocket(unsigned short port);
    SocketHandle createClientSocket(const std::string& ip, unsigned short port);

    void fileServerProcess();
    /** Reads the file name that follows a header. Returns false on a bad length or a
        failed read; the caller then drops the session. */
    bool readPeerFileName(SocketHandle sock, const FileHeader& header,
                          const std::string& statusPrefix, std::string& out);
    void clientHandler(SocketHandle sock, const std::string& clientIp, unsigned short clientPort);

    // push uses m_connected as its run flag; the cancel flag takes effect at a chunk boundary.
    // connectionGen == 0 disables the generation check (used for server-side pull serving).
    int sendSliceData(SocketHandle sock, const std::string& filePath, uint64_t fileSize,
                      const std::atomic<bool>& runFlag,
                      const std::shared_ptr<std::atomic<bool>>& cancelFlag,
                      uint64_t connectionGen);
    // Pull receive loop: mirrors the server's CMD_DATA semantics (order, CRC, write checks)
    int receivePullData(SocketHandle sock, const std::string& fileName, uint64_t fileSize,
        const std::shared_ptr<std::atomic<bool>>& cancelFlag,
        uint64_t connectionGen);
    // Own cancel flag per client transfer; the weak_ptr does not extend its life, so
    // it expires when the transfer ends
    std::shared_ptr<std::atomic<bool>> beginTransfer();
    int sendHeader(SocketHandle sock, const void* data, size_t len);
    int sendHeader(SocketHandle sock, const FileHeader& header);
    int sendHeader(SocketHandle sock, const FileHeader& header, uint64_t connectionGen);
    int recvHeader(SocketHandle sock, FileHeader& header);

    // LAN discovery background loops (each on its own thread)
    void broadcastLoop();
    void discoveryLoop();

    // Stop broadcasting: interrupt() passes false (reap the thread without waiting),
    // stopServer() passes true and joins
    void stopBroadcastInternal(bool joinThread);

    // Interface binding: pick and advertise the address, pin the socket to m_bindInterface
    std::string resolveBindIP() const;
    std::string bindInterfaceSnapshot() const;
    static std::string interfaceIPv4(const std::string& ifname);
    static bool isMulticastIPv4(uint32_t addr);
    bool bindSocketToInterface(SocketHandle sock) const;

    std::string savePath() const;

private:
    std::atomic<SocketHandle> m_serverSock{ SCADUP_INVALID_SOCKET };
    SocketHandle m_clientSock;
    std::atomic<uint64_t> m_connectionGen{ 0 };  // incremented on every connect/disconnect, to spot a reused fd

    std::atomic<bool> m_serverRunning;
    std::atomic<bool> m_connected;
    std::atomic<bool> m_backoffEnabled;  // whether ENOTCONN uses the exponential backoff (false by default)
    std::atomic<uint64_t> m_transferCurrent{ 0 };
    std::atomic<uint64_t> m_transferTotal{ 0 };

    // Broadcasting is on by default; the UI can turn it off and it takes effect right away
    std::atomic<bool> m_discoveryEnabled{ true };
    std::atomic<bool> m_broadcastRunning{ false };
    std::thread m_broadcastThread;
    std::atomic<SocketHandle> m_broadcastSock{ SCADUP_INVALID_SOCKET };
    std::string m_announceIp;  // LAN IP advertised in the beacon
    unsigned short m_announcePort{ 0 };
    std::atomic<uint32_t> m_discoveryAddr{ 0xFFFFFFFFu };  // 255.255.255.255, network byte order
    std::atomic<unsigned short> m_discoveryPort{ DISCOVERY_PORT };
    std::mutex m_broadcastMutex;  // serializes start/stopBroadcast

    // Peer beacon listener
    std::atomic<bool> m_discoveryRunning{ false };
    std::thread m_discoveryThread;
    std::atomic<SocketHandle> m_discoverySock{ SCADUP_INVALID_SOCKET };
    mutable std::mutex m_discoveredPeersMutex;
    std::vector<std::pair<std::string, unsigned short>> m_discoveredPeers;
    ThreadSafeDiscoveryCallback m_discoveryCallback;  // optional (ip, port) callback for each beacon
    std::mutex m_discoveryLifecycleMutex;  // serializes startDiscovery/cancelDiscovery

    // Interface the broadcast/discovery is pinned to ("" = auto)
    std::string m_bindInterface;
    mutable std::mutex m_bindMutex;  // guards m_bindInterface

    // Serializes postLocalFile: there is only one cancel flag, so concurrent sends
    // would cancel the wrong transfer
    std::mutex m_transferMutex;
    std::mutex m_cancelMutex;
    std::weak_ptr<std::atomic<bool>> m_activeCancel;

    // Partial files recorded on CMD_CANCEL: original file name -> path on disk,
    // waiting for the peer's CMD_DELETE
    std::map<std::string, std::string> m_cancelledPartials;
    std::mutex m_partialMutex;

    std::thread m_serverThread;
    // One async task per client; the finished ones are reaped at accept time so the
    // list cannot grow
    std::vector<std::future<void>> m_clientFutures;

    std::mutex m_sendMutex;
    std::mutex m_clientThreadMutex;
    mutable std::mutex m_stateMutex;  // guards m_savePath / m_serverIp / m_serverPort / the callback

    std::string m_savePath;
    std::string m_serverIp;
    unsigned short m_serverPort;

    ThreadSafeProgressCallback m_progressCallback;
    ThreadSafePullResolver m_pullPathResolver;

    ClientSessionMgr m_sessionMgr;
};

#endif // SCADUP_FILEMSG_H
