#include "common/EndToEnd.h"

#include "transfer/FileMsgSocket.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <utility>


namespace Scadup {

static int mapSetupError(int rc)
{
    return rc >= 0 ? E2E_OK : E2E_ERR_SETUP;
}

static int mapIoError(int rc)
{
    return rc >= 0 ? E2E_OK : E2E_ERR_IO;
}

class EndToEnd::Impl {
public:
    Impl()
    {
        m_engine.setProgressCallback([this](uint64_t current, uint64_t total,
                                            const std::string& status, uint8_t event) {
            pushEvent(event, current, total, status);
        });
    }

    ~Impl()
    {
        m_engine.setProgressCallback(nullptr);
        cancelDiscovery();
        m_engine.stopServer();
        m_engine.disconnect();
    }

    int setupServer(uint16_t port)
    {
        return mapSetupError(m_engine.startServer(
            port == 0 ? FileMsgSocket::DEFAULT_PORT : port));
    }

    int setupClient(const char* ip, uint16_t port)
    {
        if (ip == nullptr || ip[0] == '\0' || port == 0) return E2E_ERR_INVALID_ARG;
        return mapSetupError(m_engine.connectToServer(ip, port));
    }

    void interrupt() { m_engine.interrupt(); }
    void stopServer() { m_engine.stopServer(); }
    void quit() { m_engine.disconnect(); }

    int postLocalFile(const std::string& path)
    {
        if (path.empty()) return E2E_ERR_INVALID_ARG;
        if (!m_engine.isConnected()) return E2E_ERR_NOT_RUNNING;
        const int rc = m_engine.postLocalFile(path);
        reportError(rc, "send file");
        return mapIoError(rc);
    }

    int requestFile(const std::string& ip, uint16_t port, const std::string& fileName)
    {
        if (ip.empty() || port == 0 || fileName.empty()) return E2E_ERR_INVALID_ARG;
        const int rc = m_engine.requestFile(ip, port, fileName);
        if (rc == -8) return E2E_ERR_CANCELLED;
        reportError(rc, "request file");
        return mapIoError(rc);
    }

    void cancelTransfer() { m_engine.cancelTransfer(); }

    int deletePartialFile(const std::string& name)
    {
        if (name.empty()) return E2E_ERR_INVALID_ARG;
        return mapIoError(m_engine.deletePartialFile(name));
    }

    void setSavePath(const std::string& path)
    {
        m_engine.setSavePath(path.empty() ? "." : path);
    }
    void setPullPathResolver(std::function<std::string(const std::string&)> resolver)
    {
        m_engine.setPullPathResolver(std::move(resolver));
    }

    std::vector<E2E_EventRecord> drainEvents()
    {
        std::lock_guard<std::mutex> lock(m_eventMutex);
        std::vector<E2E_EventRecord> out;
        out.swap(m_events);
        return out;
    }

    void setBackoffEnabled(bool enabled) { m_engine.setBackoffEnabled(enabled); }
    void setDiscoveryEnabled(bool enabled) { m_engine.setDiscoveryEnabled(enabled); }
    void setDiscoveryEndpoint(const std::string& address, unsigned short port)
    {
        m_engine.setDiscoveryEndpoint(address, port);
    }

    int startDiscovery()
    {
        cancelDiscovery();
        return m_engine.startDiscovery() == 0 ? E2E_OK : E2E_ERR_SETUP;
    }
    void setDiscoveryCallback(
        std::function<void(const std::string&, uint16_t)> cb)
    {
        if (!cb) {
            m_engine.setDiscoveryCallback(nullptr);
            return;
        }
        m_engine.setDiscoveryCallback(
            [cb](const std::string& ip, unsigned short port) { cb(ip, port); });
    }

    std::vector<E2E_DiscoveredPeer> discoveredPeers() const
    {
        std::vector<E2E_DiscoveredPeer> out;
        for (const auto& peer : m_engine.discoveredPeers()) {
            E2E_DiscoveredPeer item;
            item.ip = peer.first;
            item.port = peer.second;
            out.push_back(item);
        }
        return out;
    }

    void cancelDiscovery()
    {
        m_engine.cancelDiscovery();
    }

    bool isConnected() const { return m_engine.isConnected(); }
    bool isServerRunning() const { return m_engine.isServerRunning(); }
    bool isBroadcasting() const { return m_engine.isBroadcasting(); }
    bool isDiscoveryEnabled() const { return m_engine.isDiscoveryEnabled(); }
    bool isDiscoveryRunning() const { return m_engine.isDiscoveryRunning(); }
    uint64_t transferCurrent() const { return m_engine.transferCurrent(); }
    uint64_t transferTotal() const { return m_engine.transferTotal(); }
    int clientCount() const { return m_engine.getClientCount(); }

private:
    void pushEvent(uint32_t event, uint64_t current, uint64_t total,
                   const std::string& detail)
    {
        std::lock_guard<std::mutex> lock(m_eventMutex);
        constexpr size_t kMaxQueuedEvents = 1024;
        if (m_events.size() >= kMaxQueuedEvents) {
            auto it = std::find_if(m_events.begin(), m_events.end(),
                [](const E2E_EventRecord& e) { return e.event == E2E_NONE; });
            m_events.erase(it == m_events.end() ? m_events.begin() : it);
        }
        E2E_EventRecord record;
        record.event = event;
        record.current = current;
        record.total = total;
        record.detail = detail;
        m_events.push_back(std::move(record));
    }

    void reportError(int rc, const char* what)
    {
        if (rc >= 0) return;
        char detail[128];
        snprintf(detail, sizeof(detail), "%s failed: %d", what, rc);
        pushEvent(E2E_ERROR, 0, 0, detail);
    }

private:
    FileMsgSocket m_engine;
    std::mutex m_eventMutex;
    std::vector<E2E_EventRecord> m_events;
};

EndToEnd::EndToEnd() : m_impl(new Impl()) {}
EndToEnd::~EndToEnd() { delete m_impl; }

int EndToEnd::setup(uint16_t port) { return m_impl->setupServer(port); }
int EndToEnd::setup(const char* ip, uint16_t port) { return m_impl->setupClient(ip, port); }
void EndToEnd::interrupt() { m_impl->interrupt(); }
void EndToEnd::stopServer() { m_impl->stopServer(); }
void EndToEnd::quit() { m_impl->quit(); }
int EndToEnd::postLocalFile(const std::string& filePath) { return m_impl->postLocalFile(filePath); }
int EndToEnd::requestFile(const std::string& ip, uint16_t port, const std::string& fileName)
{
    return m_impl->requestFile(ip, port, fileName);
}
void EndToEnd::cancelTransfer() { m_impl->cancelTransfer(); }
int EndToEnd::deletePartialFile(const std::string& fileName) { return m_impl->deletePartialFile(fileName); }
void EndToEnd::setSavePath(const std::string& path) { m_impl->setSavePath(path); }
void EndToEnd::setPullPathResolver(std::function<std::string(const std::string&)> resolver)
{
    m_impl->setPullPathResolver(std::move(resolver));
}
std::vector<E2E_EventRecord> EndToEnd::drainEvents() { return m_impl->drainEvents(); }
void EndToEnd::setBackoffEnabled(bool enabled) { m_impl->setBackoffEnabled(enabled); }
void EndToEnd::setDiscoveryEnabled(bool enabled) { m_impl->setDiscoveryEnabled(enabled); }
void EndToEnd::setDiscoveryEndpoint(const std::string& address, uint16_t port)
{
    m_impl->setDiscoveryEndpoint(address, port);
}
int EndToEnd::startDiscovery() { return m_impl->startDiscovery(); }
void EndToEnd::setDiscoveryCallback(
    std::function<void(const std::string&, uint16_t)> cb)
{
    m_impl->setDiscoveryCallback(std::move(cb));
}
std::vector<E2E_DiscoveredPeer> EndToEnd::discoveredPeers() const { return m_impl->discoveredPeers(); }
void EndToEnd::cancelDiscovery() { m_impl->cancelDiscovery(); }
bool EndToEnd::isConnected() const { return m_impl->isConnected(); }
bool EndToEnd::isServerRunning() const { return m_impl->isServerRunning(); }
bool EndToEnd::isBroadcasting() const { return m_impl->isBroadcasting(); }
bool EndToEnd::isDiscoveryEnabled() const { return m_impl->isDiscoveryEnabled(); }
bool EndToEnd::isDiscoveryRunning() const { return m_impl->isDiscoveryRunning(); }
uint64_t EndToEnd::transferCurrent() const { return m_impl->transferCurrent(); }
uint64_t EndToEnd::transferTotal() const { return m_impl->transferTotal(); }
int EndToEnd::clientCount() const { return m_impl->clientCount(); }

uint16_t EndToEnd::defaultPort() { return FileMsgSocket::DEFAULT_PORT; }
size_t EndToEnd::maxChunk() { return FileMsgSocket::MAX_CHUNK_SIZE; }

} // namespace Scadup
