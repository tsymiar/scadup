#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Scadup {

/**
 * Brokerless, point-to-point file transfer and LAN discovery.
 *
 * Same style as Broker / Publisher / Subscriber: setup() starts the TCP listener or a
 * client connection, quit() closes the client, stopServer() closes the listener.
 * File data travels over TCP (default 8800), FTF-DISCOVER beacons over UDP (default 8801).
 */
enum E2E_Event {
    E2E_NONE = 0,               /**< routine progress update */
    E2E_CONNECTED = 1,          /**< peer session opened */
    E2E_DISCONNECTED = 2,       /**< peer session closed */
    E2E_RECEIVE_START = 3,      /**< incoming transfer accepted */
    E2E_TRANSFER_COMPLETE = 4,  /**< file fully written */
    E2E_TRANSFER_CANCELLED = 5,
    E2E_REQUEST_PULL = 6,       /**< reserved protocol value; pull is not supported */
    E2E_SEND_START = 7,         /**< remote accepted our send */
    E2E_ERROR = 8               /**< local error; detail is diagnostic */
};

enum E2E_Result {
    E2E_OK = 0,
    E2E_ERR_INVALID_ARG = -1,
    E2E_ERR_NOT_RUNNING = -2,
    E2E_ERR_SETUP = -3,
    E2E_ERR_IO = -4,
    E2E_ERR_CANCELLED = -5
};

/** A queued progress/state event. `detail` is copied when the event is emitted. */
struct E2E_EventRecord {
    uint32_t event;
    uint64_t current;
    uint64_t total;
    std::string detail;
};

/** A peer seen via `FTF-DISCOVER` beacons on UDP 8801. */
struct E2E_DiscoveredPeer {
    std::string ip;
    uint16_t port;
};

class EndToEnd {
public:
    EndToEnd();
    ~EndToEnd();
    EndToEnd(const EndToEnd&) = delete;
    EndToEnd& operator=(const EndToEnd&) = delete;

    /** Start the TCP listener. Port 0 uses defaultPort(). */
    int setup(uint16_t port = 0);

    /** Connect this endpoint to a remote server. */
    int setup(const char* ip, uint16_t port);

    /** Stop the TCP listener and close accepted sessions. */
    void stopServer();
    /** Fast, non-blocking shutdown safe on a UI thread; background deletion joins the threads. */
    void interrupt();

    /** Close the client connection. */
    void quit();

    /** Push a local file to the connected server. Blocks until done. */
    int postLocalFile(const std::string& filePath);

    /** Pull a file from a peer; connects to ip:port and blocks until done. */
    int requestFile(const std::string& ip, uint16_t port, const std::string& fileName);

    /** Cancel the active transfer at the next chunk boundary. */
    void cancelTransfer();

    /** Ask the peer to delete a partial file left by a cancelled transfer. */
    int deletePartialFile(const std::string& fileName);

    /** Directory for received files. Empty means the current directory. */
    void setSavePath(const std::string& path);
    /** Fallback resolver when an inbox file is missing for a pull request. */
    void setPullPathResolver(std::function<std::string(const std::string&)> resolver);

    /** Drain all queued progress/state events since the last call. */
    std::vector<E2E_EventRecord> drainEvents();

    /** Enable exponential backoff on dead connections. */
    void setBackoffEnabled(bool enabled);

    /** Enable LAN beacons emitted while the server runs. */
    void setDiscoveryEnabled(bool enabled);
    /** Set the UDP discovery endpoint ("" = broadcast, 224.x-239.x = multicast + broadcast
     *  fallback). Port 0 keeps the current port. */
    void setDiscoveryEndpoint(const std::string& address, uint16_t port = 8801);

    /** Start the UDP beacon listener. Returns E2E_OK when it started. */
    int startDiscovery();
    /** Optional callback invoked for every discovered beacon (ip, port). */
    void setDiscoveryCallback(std::function<void(const std::string&, uint16_t)> cb);

    /** Snapshot of peers seen since discovery started. */
    std::vector<E2E_DiscoveredPeer> discoveredPeers() const;

    /** Stop the UDP beacon listener. */
    void cancelDiscovery();

    bool isConnected() const;
    bool isServerRunning() const;
    bool isBroadcasting() const;
    bool isDiscoveryEnabled() const;
    bool isDiscoveryRunning() const;
    uint64_t transferCurrent() const;
    uint64_t transferTotal() const;
    int clientCount() const;

    static uint16_t defaultPort();
    static size_t maxChunk();

private:
    class Impl;
    Impl* m_impl;
};

} // namespace Scadup
