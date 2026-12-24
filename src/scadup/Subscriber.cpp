#include "common/Scadup.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#ifndef _WIN32
// On Windows recv()/send()/shutdown() come from winsock2.h, pulled in by common/Scadup.h
#include <sys/socket.h>
#endif

#define LOG_TAG "Subscriber"
#include "../utils/logging.h"
#include "../utils/threadpool.hpp"

using namespace Scadup;
/** "Give up" flag from Broker.cpp; reset here so a new subscription round can reconnect */
extern std::atomic<bool> g_state;

std::atomic<bool> Subscriber::s_exit(false);

Subscriber::Subscriber() = default;

namespace {
    /** A message plus its own body: callbacks run later on the pool, so the body cannot
        live in the caller's buffer */
    struct OwnedMessage {
        Message msg{ };
        std::string content{ };
    };

    /** Active subscriber sockets, so the static exit() can wake every subscriber blocked
        in recv() without closing their fd */
    std::mutex s_registryMutex;
    std::vector<SOCKET> s_activeSockets;

    void registerSocket(SOCKET sock)
    {
        std::lock_guard<std::mutex> lock(s_registryMutex);
        if (std::find(s_activeSockets.begin(), s_activeSockets.end(), sock)
            == s_activeSockets.end()) {
            s_activeSockets.push_back(sock);
        }
    }

    void unregisterSocketLocked(SOCKET sock)
    {
        s_activeSockets.erase(std::remove(s_activeSockets.begin(), s_activeSockets.end(), sock),
            s_activeSockets.end());
    }
}

int Subscriber::setup(const char* ip, unsigned short port)
{
    /* Reset the process-wide flags, or a Subscriber works only once per process:
       s_exit makes a new subscribe() return at once, g_state fails every reconnect. */
    s_exit = false;
    m_exit = false;
    g_state = false;
    const SOCKET sock = socket2Broker(ip, port, m_ssid, CONNECT_TRIES);
    m_socket.store(sock);
    if (!sockValid(sock)) {
        LOGE("socket set to Broker fail, invalid socket!");
        return -1;
    }
    registerSocket(sock);
    /* Default one-to-one id: the local address the broker sees for this connection */
    struct sockaddr_in local {};
    socklen_t len = sizeof(local);
    if (getsockname(sock, reinterpret_cast<struct sockaddr*>(&local), &len) == 0) {
        m_dstId = static_cast<uint64_t>(local.sin_addr.s_addr);
        LOGI("subscriber local address [%s], one-to-one id 0x%llx",
            inet_ntoa(local.sin_addr), static_cast<unsigned long long>(m_dstId));
    } else {
        LOGW("getsockname fail: %s", lastSockError().c_str());
    }
    m_pool.reset(new threadpool());
    m_pool->start(3);
    return 0;
}

ssize_t Subscriber::subscribe(uint32_t topic, RECV_CALLBACK callback, uint64_t dstId)
{
    LOGI("subscribe topic=0x%04x, ssid=0x%llx, dst=0x%llx", topic,
        static_cast<unsigned long long>(m_ssid),
        static_cast<unsigned long long>(dstId != 0 ? dstId : m_dstId));
    const SOCKET sock = m_socket.load();
    if (!sockValid(sock)) {
        LOGE("Socket(%d) invalid, setup() first!", (int)sock);
        return -1;
    }
    Header head{ };
    head.flag = SUBSCRIBER;
    head.ssid = m_ssid;
    head.topic = topic;
    head.dst = (dstId != 0 ? dstId : m_dstId);
    head.cmd = CMD_DATA;
    head.size = HEAD_SIZE;
    ssize_t len = writes(sock, &head, HEAD_SIZE);
    if (len != (ssize_t)HEAD_SIZE) {
        // %llx, not %x: ssid is uint64_t, which %x would read as 32 bits of it
        LOGE("Write to sock %d, ssid 0x%08llx failed!", (int)sock,
            static_cast<unsigned long long>(m_ssid));
        m_socket.store(INVALID_FD);
        std::lock_guard<std::mutex> regLock(s_registryMutex);
        unregisterSocketLocked(sock);
        Close(sock);
        return -1;
    }
    m_subThread = std::this_thread::get_id();
    m_isSubscribed = true;
    m_pool->start(3);
    // Keep-alive starts after the registration, so the broker knows us as a subscriber
    std::function<void(SOCKET, std::atomic<bool>&)> func = [this](SOCKET sock, std::atomic<bool>& exit) -> void {
        try {
            LOGI("start keep-alive task");
            keepAlive(sock, exit);
        } catch (const std::exception& e) {
            LOGE("Exception in keep-alive task: %s", e.what());
        } catch (...) {
            LOGE("Unknown exception in keep-alive task");
        }
        };
    m_pool->enqueue(func, sock, std::ref(m_exit));

    const size_t sz1 = sizeof(Message::Payload::status);
    const size_t headSize = HEAD_SIZE + sz1;
    int32_t state = 0;
    do {
        if (m_exit || s_exit) {
            LOGW("Subscribe will exit");
            break;
        }
        // No sleep here: recv() blocks until a whole message arrives
        Message msg = { };
        len = sockRecvAll(sock, &msg, headSize);
        if (len != (ssize_t)headSize) {
            // exit() shut the socket down, so this returned at once: a deliberate stop
            if (m_exit || s_exit) {
                LOGW("Subscribe exit, recv stopped");
                break;
            }
            LOGE("Receive msg fail[%zd] sock=%d, %s", len, (int)sock,
                lastSockError().c_str());
            state = -2;
            break;
        }
        if (msg.head.size < headSize) {
            // Control frame without payload: nothing to hand to the callback
            LOGD("control header cmd=0x%02x size=%u", msg.head.cmd, msg.head.size);
            continue;
        }
        const size_t length = static_cast<size_t>(msg.head.size) - headSize;
        if (length > MAX_PAYLOAD) {
            LOGE("Body length(%lu) out of range, head.size=%u",
                (unsigned long)length, msg.head.size);
            state = -6;
            break;
        }
        // The message owns its body directly: one allocation, and the shared_ptr keeps
        // it alive until the callback runs.
        auto owned = std::make_shared<OwnedMessage>();
        owned->content.resize(length + 1, '\0');
        len = sockRecvAll(sock, &owned->content[0], length);
        if (len != (ssize_t)length) {
            if (m_exit || s_exit) {
                LOGW("Subscribe exit, body recv stopped");
                break;
            }
            LOGE("Receive body fail[%zd], sock=%d, %s", len, (int)sock,
                lastSockError().c_str());
            state = -5;
            break;
        }
        // std::string keeps a NUL at content[length] after resize
        owned->content.resize(length);
        owned->msg.head = msg.head;
        memcpy(owned->msg.payload.status, msg.payload.status, sz1);
        // status is 8 bytes with no terminator; add one so a C-string read stays in bounds
        owned->msg.payload.status[sz1 - 1] = '\0';
        if (length > 0) {
            owned->msg.payload.content = &owned->content[0];
        }
        // Authoritative length: content is NUL-terminated too, but embedded zeros would
        // make strlen() report less
        owned->msg.payload.length = length;
        if (callback != nullptr) {
            m_pool->enqueue([owned, callback]() { callback(owned->msg); });
        } else {
            // No callback: log it, so a bare subscribe() is still usable.
            // %.64s keeps a 4MB payload out of the log
            LOGI("message topic=0x%04x status=[%s] payload=[%.64s]",
                owned->msg.head.topic, owned->msg.payload.status,
                owned->msg.payload.content != nullptr ? owned->msg.payload.content : "");
        }
    } while (!m_exit && !s_exit);
    m_isSubscribed = false;
    quit();
    return state;
}

void Subscriber::keepAlive(SOCKET socket, std::atomic<bool>& exit)
{
    while (!exit && !s_exit) {
        Header head{ };
        head.cmd = CMD_KEEPALIVE;
        head.ssid = m_ssid;
        head.flag = SUBSCRIBER;
        head.size = HEAD_SIZE;
        if (writes(socket, &head, HEAD_SIZE) != (ssize_t)HEAD_SIZE) {
            LOGE("Write to sock[%d] keep-alive fail: %s", (int)socket,
                lastSockError().c_str());
            // Wake the subscribe loop blocked in recv(); the socket belongs to quit()
            shutdown(socket, SHUT_RDWR);
            break;
        }
        // Sleep in 100ms ticks so stop()/quit() does not wait a full 300ms per keep-alive.
        for (int i = 0; i < 3 && !exit && !s_exit; ++i) {
            Wait(Time100ms);
        }
    }
}

Subscriber::~Subscriber()
{
    quit();
}

void Subscriber::quit()
{
    m_exit = true;
    // An external quit() must not close the fd while subscribe() is blocked in recv():
    // wake recv() with shutdown() and let the subscribe loop close it.
    if (m_isSubscribed.load() && std::this_thread::get_id() != m_subThread) {
        const SOCKET sock = m_socket.load();
        if (sockValid(sock)) shutdown(sock, SHUT_RDWR);
        return;
    }
    std::lock_guard<std::mutex> lock(m_quitMutex);
    const SOCKET sock = m_socket.exchange(INVALID_FD);
    if (sockValid(sock)) {
        Header head{ };
        head.cmd = CMD_QUIT;
        head.size = HEAD_SIZE;
        // MSG_NOSIGNAL: sending to a closed peer raises SIGPIPE, fatal on Android
        ::send(sock, reinterpret_cast<char*>(&head), HEAD_SIZE, MSG_NOSIGNAL);
        // Retire keepAlive before closing the fd: it must not write to a closed socket
        shutdown(sock, SHUT_RDWR);
        if (m_pool) m_pool->stop();
        // Close and unregister under the registry lock, so a concurrent static exit()
        // cannot shutdown a reused socket number
        std::lock_guard<std::mutex> regLock(s_registryMutex);
        Close(sock);
        unregisterSocketLocked(sock);
    } else if (m_pool) {
        m_pool->stop();
    }
    m_pool.reset();
}

void Subscriber::exit()
{
    abandon();
    s_exit = true;
    // Wake every subscription blocked in recv(); quit() closes the fd
    std::lock_guard<std::mutex> lock(s_registryMutex);
    for (SOCKET sock : s_activeSockets) {
        if (sockValid(sock)) {
            shutdown(sock, SHUT_RDWR);
        }
    }
}
