// Functional tests against the public C++ API (not the command line tool).
// Covers Pub/Sub, binary/large payloads, broker restart, static exit(), E2E transfer.
#include <scadup.h>
#include <endtoend.h>
#include <fileutil.h>
#include <logging.h>
#include <transfer/FileMsgSocket.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#include <direct.h>
#define makeDir _mkdir
#define removeDir _rmdir
#else
#include <unistd.h>
#include <sys/stat.h>
#define makeDir(p) mkdir((p), 0700)
#define removeDir(p) rmdir(p)
#endif

using namespace Scadup;

static int g_checks = 0;
static int g_failures = 0;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        ++g_failures; \
        std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond << std::endl; \
    } \
} while (0)

/** The loopback address with the given port */
static struct sockaddr_in loopbackAddr(uint16_t port)
{
    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    return addr;
}

static unsigned short pickFreePort()
{
    SOCKET sock = INVALID_FD;
    if (!makeSocket(sock)) return 0;
    struct sockaddr_in addr = loopbackAddr(0);
    if (::bind(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        Close(sock);
        return 0;
    }
    socklen_t len = sizeof(addr);
    unsigned short port = 0;
    if (::getsockname(sock, reinterpret_cast<struct sockaddr*>(&addr), &len) == 0) {
        port = ntohs(addr.sin_port);
    }
    Close(sock);
    return port;
}

/** Polls the predicate every 50ms until it succeeds or the timeout is reached */
template <typename Predicate>
static bool waitFor(Predicate ready, int timeoutMs)
{
    for (int i = 0; i < timeoutMs / 50; ++i) {
        if (ready()) return true;
        Wait(50);
    }
    return false;
}

static bool waitPort(unsigned short port, int timeoutMs)
{
    return waitFor([port]() {
        SOCKET sock = connect("127.0.0.1", port, 0);
        if (!sockValid(sock)) return false;
        Close(sock);
        return true;
    }, timeoutMs);
}

struct Inbox {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> items;
    std::vector<uint32_t> topics;

    void push(const Message& msg)
    {
        std::lock_guard<std::mutex> lock(mutex);
        items.push_back(msg.payload.content != nullptr
            ? std::string(msg.payload.content, msg.payload.length) : std::string());
        topics.push_back(msg.head.topic);
        cv.notify_all();
    }
    bool waitCount(size_t n, int timeoutMs)
    {
        std::unique_lock<std::mutex> lock(mutex);
        return cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
            [this, n]() { return items.size() >= n; });
    }
    bool pop(std::string& body, uint32_t& topic, int timeoutMs)
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (!cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                [this]() { return !items.empty(); })) {
            return false;
        }
        body = items.front();
        topic = topics.front();
        items.erase(items.begin());
        topics.erase(topics.begin());
        return true;
    }
    size_t size()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return items.size();
    }
    void clear()
    {
        std::lock_guard<std::mutex> lock(mutex);
        items.clear();
        topics.clear();
    }
};

static bool waitForRegistration(Publisher& pub, uint32_t topic, uint64_t dst, int expected)
{
    return waitFor([&]() {
        return pub.publish(topic, "ready", dst) > 0 && pub.delivered() == expected;
    }, 3000);
}

static bool writeFile(const std::string& path, const std::string& data)
{
    std::ofstream file(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!file.is_open()) return false;
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    return file.good();
}

static bool readFile(const std::string& path, std::string& data)
{
    std::ifstream file(path.c_str(), std::ios::binary);
    if (!file.is_open()) return false;
    data.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return file.good() || file.eof();
}

static bool waitForFile(const std::string& path, size_t expectedSize, int timeoutMs)
{
    return waitFor([&]() {
        std::string data;
        return readFile(path, data) && data.size() == expectedSize;
    }, timeoutMs);
}

static bool hasEvent(const std::vector<E2E_EventRecord>& events, uint32_t event)
{
    for (size_t i = 0; i < events.size(); ++i) {
        if (events[i].event == event) return true;
    }
    return false;
}

// RECV_CALLBACK is a plain function pointer, so route messages through static inboxes.
// Registration probes ("ready") can arrive after the caller moved on: filter them out.
static Inbox g_inboxA, g_inboxB, g_inbox2;
static bool isProbe(const Message& m)
{
    return m.payload.length == 5 && m.payload.content != nullptr
        && std::memcmp(m.payload.content, "ready", 5) == 0;
}
static void recvA(const Message& m) { if (!isProbe(m)) g_inboxA.push(m); }
static void recvB(const Message& m) { if (!isProbe(m)) g_inboxB.push(m); }
static void recv2(const Message& m) { if (!isProbe(m)) g_inbox2.push(m); }

static void testFileUtils()
{
    std::cout << "[test] FileUtils" << std::endl;
    const std::string cfg = "IP=127.0.0.1\r\nREPORT=9999\nPORT = 12345 & extra\nNOEQUAL\n";
    CHECK(FileUtils::getVariable(cfg, "IP") == "127.0.0.1");
    CHECK(FileUtils::getVariable(cfg, "PORT") == "12345");
    CHECK(FileUtils::getVariable(cfg, "REPORT") == "9999");
    CHECK(FileUtils::getVariable(cfg, "NOEQUAL").empty());
    CHECK(FileUtils::getVariable(cfg, "MISSING").empty());
    CHECK(FileUtils::GetFileStringContent("scadup-functional-no-such-file").empty());
}

static void testPubSub()
{
    std::cout << "[test] Pub/Sub" << std::endl;
    const unsigned short port = pickFreePort();
    CHECK(port != 0);
    if (port == 0) return;

    Broker& broker = Broker::instance();
    CHECK(broker.setup(port) == 0);
    std::thread brokerThread([&broker]() { broker.broker(); });
    CHECK(waitPort(port, 3000));

    const uint32_t TOPIC_A = 0x1234;
    const uint32_t TOPIC_B = 0x5678;
    const uint64_t DST_A = 0x050010acULL;
    Inbox& inboxA = g_inboxA;
    Inbox& inboxB = g_inboxB;
    inboxA.clear();
    inboxB.clear();
    Subscriber subA, subB;
    CHECK(subA.setup("127.0.0.1", port) == 0);
    CHECK(subB.setup("127.0.0.1", port) == 0);
    std::thread threadA([&]() { subA.subscribe(TOPIC_A, recvA, DST_A); });
    std::thread threadB([&]() { subB.subscribe(TOPIC_B, recvB); });

    Publisher pub;
    CHECK(pub.setup("127.0.0.1", port) == 0);
    CHECK(waitForRegistration(pub, TOPIC_A, 0, 1));
    CHECK(waitForRegistration(pub, TOPIC_B, 0, 1));
    inboxA.clear();
    inboxB.clear();

    // Binary payload with embedded NULs and non-UTF8 bytes.
    const std::string binary("ab\0cd\xff", 6);
    CHECK(pub.publish(TOPIC_A, binary) > 0);
    CHECK(pub.delivered() == 1);
    std::string body;
    uint32_t topic = 0;
    CHECK(inboxA.pop(body, topic, 3000));
    CHECK(topic == TOPIC_A);
    CHECK(body == binary);
    CHECK(inboxB.size() == 0);

    // Large payload spanning many recv() calls.
    std::string big(1024 * 1024, '\0');
    for (size_t i = 0; i < big.size(); ++i) big[i] = static_cast<char>((i * 31) & 0xff);
    CHECK(pub.publish(TOPIC_A, big) > 0);
    CHECK(pub.delivered() == 1);
    CHECK(inboxA.pop(body, topic, 5000));
    CHECK(body == big);
    CHECK(inboxB.size() == 0);

    // Burst on the persistent publisher connection. Callbacks run on a 3-thread
    // pool per subscriber, so their completion order is not guaranteed: verify
    // the complete set of messages rather than FIFO order.
    std::vector<std::string> burstExpected;
    for (int i = 0; i < 20; ++i) {
        const std::string payload = "burst-" + std::to_string(i);
        burstExpected.push_back(payload);
        CHECK(pub.publish(TOPIC_A, payload) > 0);
    }
    CHECK(inboxA.waitCount(burstExpected.size(), 3000));
    std::vector<std::string> burstReceived;
    for (size_t i = 0; i < burstExpected.size(); ++i) {
        if (!inboxA.pop(body, topic, 3000)) break;
        CHECK(topic == TOPIC_A);
        burstReceived.push_back(body);
    }
    std::sort(burstExpected.begin(), burstExpected.end());
    std::sort(burstReceived.begin(), burstReceived.end());
    CHECK(burstReceived == burstExpected);
    CHECK(inboxA.size() == 0);

    // Unicast by registered dst id and by broker-assigned ssid.
    CHECK(pub.publish(TOPIC_A, "by-id", DST_A) > 0);
    CHECK(pub.delivered() == 1);
    CHECK(inboxA.pop(body, topic, 3000));
    CHECK(body == "by-id");
    CHECK(inboxB.size() == 0);

    CHECK(pub.publish(TOPIC_A, "by-ssid", subA.ssid()) > 0);
    CHECK(pub.delivered() == 1);
    CHECK(inboxA.pop(body, topic, 3000));
    CHECK(body == "by-ssid");
    CHECK(inboxB.size() == 0);

    // Unicast to an unknown target: broker answers CMD_ERROR with count 0.
    CHECK(pub.publish(TOPIC_A, "nobody", 0xdeadbeefULL) > 0);
    CHECK(pub.delivered() == 0);
    CHECK(inboxA.size() == 0);
    CHECK(inboxB.size() == 0);

    // Empty and oversized payloads are rejected without killing the connection.
    CHECK(pub.publish(TOPIC_A, "") == 0);
    CHECK(pub.publish(TOPIC_A, std::string(MAX_PAYLOAD + 1, 'x')) == -4);
    CHECK(pub.publish(TOPIC_A, "still-alive") > 0);
    CHECK(pub.delivered() == 1);
    CHECK(inboxA.pop(body, topic, 3000));
    CHECK(body == "still-alive");

    // Stop one subscriber: the other must keep working.
    subA.quit();
    threadA.join();
    CHECK(inboxB.size() == 0);
    CHECK(pub.publish(TOPIC_B, "b-only") > 0);
    CHECK(pub.delivered() == 1);
    CHECK(inboxB.pop(body, topic, 3000));
    CHECK(body == "b-only");

    subB.quit();
    threadB.join();
    CHECK(pub.publish(TOPIC_B, "gone") > 0);
    CHECK(pub.delivered() == 0);
    pub.quit();
    broker.exit();
    brokerThread.join();

    // Restart on the same port (SO_REUSEADDR + single checkAlive thread).
    CHECK(broker.setup(port) == 0);
    std::thread brokerThread2([&broker]() { broker.broker(); });
    CHECK(waitPort(port, 3000));
    Subscriber sub2;
    CHECK(sub2.setup("127.0.0.1", port) == 0);
    Inbox& inbox2 = g_inbox2;
    inbox2.clear();
    std::thread thread2([&]() { sub2.subscribe(TOPIC_A, recv2); });
    Publisher pub2;
    CHECK(pub2.setup("127.0.0.1", port) == 0);
    CHECK(waitForRegistration(pub2, TOPIC_A, 0, 1));
    inbox2.clear();
    CHECK(pub2.publish(TOPIC_A, "after-restart") > 0);
    CHECK(pub2.delivered() == 1);
    CHECK(inbox2.pop(body, topic, 3000));
    CHECK(body == "after-restart");

    // Static exit() must wake the blocked subscribe loop promptly.
    const auto start = std::chrono::steady_clock::now();
    Subscriber::exit();
    thread2.join();
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    CHECK(elapsedMs < 2000);
    pub2.quit();
    broker.exit();
    brokerThread2.join();
}

static void testEndToEnd()
{
    std::cout << "[test] EndToEnd" << std::endl;
    const std::string dir = "scadup-functional-" + std::to_string(getpid());
    CHECK(makeDir(dir.c_str()) == 0 || std::ifstream((dir + "/.").c_str()).good());

    const unsigned short port = pickFreePort();
    CHECK(port != 0);
    if (port == 0) return;

    EndToEnd server;
    server.setSavePath(dir);
    server.setBackoffEnabled(false);
    server.setDiscoveryEnabled(false);
    CHECK(server.setup(port) == 0);
    CHECK(server.isServerRunning());
    CHECK(server.setup(nullptr, port) == E2E_ERR_INVALID_ARG);

    EndToEnd client;
    CHECK(client.postLocalFile("") == E2E_ERR_INVALID_ARG);
    CHECK(client.postLocalFile("missing.bin") == E2E_ERR_NOT_RUNNING);
    client.cancelTransfer();
    CHECK(client.setup("127.0.0.1", port) == 0);
    CHECK(client.isConnected());

    const std::string smallData("hello\0world", 11);
    const std::string emptyData;
    std::string bigData(700 * 1024, '\0');
    for (size_t i = 0; i < bigData.size(); ++i) bigData[i] = static_cast<char>((i * 17) & 0xff);
    CHECK(writeFile("func-small.bin", smallData));
    CHECK(writeFile("func-empty.bin", emptyData));
    CHECK(writeFile("func-big.bin", bigData));

    struct Transfer {
        const char* file;
        std::string expected;
        std::string saved;
    } transfers[] = {
        { "func-small.bin", smallData, dir + "/func-small.bin" },
        { "func-small.bin", smallData, dir + "/func-small-1.bin" },
        { "func-empty.bin", emptyData, dir + "/func-empty.bin" },
        { "func-big.bin", bigData, dir + "/func-big.bin" },
    };
    for (size_t i = 0; i < sizeof(transfers) / sizeof(transfers[0]); ++i) {
        client.drainEvents();
        CHECK(client.postLocalFile(transfers[i].file) == 0);
        std::vector<E2E_EventRecord> events = client.drainEvents();
        CHECK(hasEvent(events, E2E_SEND_START));
        CHECK(hasEvent(events, E2E_TRANSFER_COMPLETE));
        CHECK(waitForFile(transfers[i].saved, transfers[i].expected.size(), 5000));
        std::string actual;
        if (readFile(transfers[i].saved, actual)) {
            CHECK(actual == transfers[i].expected);
        }
    }

    CHECK(client.deletePartialFile("nonexistent.bin") == 0);
    client.quit();
    CHECK(!client.isConnected());
    CHECK(server.transferCurrent() == bigData.size());
    CHECK(server.transferTotal() == bigData.size());

    // Pull: request a file the server has in its inbox, then verify contents and progress state.
    {
        const std::string pullDir = dir + "-pull";
        CHECK(makeDir(pullDir.c_str()) == 0 || std::ifstream((pullDir + "/.").c_str()).good());
        EndToEnd puller;
        puller.setSavePath(pullDir);
        puller.setDiscoveryEnabled(false);
        CHECK(puller.requestFile("127.0.0.1", port, "func-small.bin") == E2E_OK);
        std::vector<E2E_EventRecord> events = puller.drainEvents();
        CHECK(hasEvent(events, E2E_RECEIVE_START));
        CHECK(hasEvent(events, E2E_TRANSFER_COMPLETE));
        CHECK(puller.transferCurrent() == smallData.size());
        CHECK(puller.transferTotal() == smallData.size());
        std::string pulled;
        if (readFile(pullDir + "/func-small.bin", pulled)) {
            CHECK(pulled == smallData);
        }
        // Pulling a missing file is rejected cleanly (RESP_ACCEPT absent)
        CHECK(puller.requestFile("127.0.0.1", port, "no-such-file.bin") < 0);
        puller.quit();
        std::remove((pullDir + "/func-small.bin").c_str());
        removeDir(pullDir.c_str());
    }

    // Discovery snapshot + idempotent start/stop (UDP 8801 may be occupied on CI).
    EndToEnd disc;
    const int discRc = disc.startDiscovery();
    CHECK(discRc == E2E_OK || discRc == E2E_ERR_SETUP);
    if (discRc == E2E_OK) {
        CHECK(disc.startDiscovery() == E2E_OK);
        (void)disc.discoveredPeers();
        disc.cancelDiscovery();
    }
    disc.cancelDiscovery();

    // Stop and restart the server on the same port; the sender reconnects cleanly.
    server.stopServer();
    CHECK(!server.isServerRunning());
    CHECK(server.setup(port) == 0);
    EndToEnd client2;
    CHECK(client2.setup("127.0.0.1", port) == 0);
    CHECK(client2.postLocalFile("func-small.bin") == 0);
    CHECK(waitForFile(dir + "/func-small-2.bin", smallData.size(), 5000));
    client2.quit();
    server.stopServer();

    std::remove("func-small.bin");
    std::remove("func-empty.bin");
    std::remove("func-big.bin");
    const char* savedNames[] = {
        "func-small.bin", "func-small-1.bin", "func-small-2.bin",
        "func-empty.bin", "func-big.bin"
    };
    for (size_t i = 0; i < sizeof(savedNames) / sizeof(savedNames[0]); ++i) {
        std::remove((dir + "/" + savedNames[i]).c_str());
    }
    removeDir(dir.c_str());
}

// --- Mac/Transfer wire compatibility ---
// Independent big-endian encoder/decoder for the 64-byte TransferEngine header,
// without any scadup header, so this checks the actual wire bytes.
#pragma pack(push, 1)
struct MacWireHeader {
    uint8_t magic[4];
    uint8_t version;
    uint16_t cmd;
    uint32_t fileNameLen;
    uint64_t fileSize;
    uint32_t chunkSize;
    uint32_t chunkCount;
    uint32_t currentChunk;
    uint64_t transSize;
    uint8_t event;
    uint32_t crc32;
    uint8_t reserved[20];
};
#pragma pack(pop)
static_assert(sizeof(MacWireHeader) == 64, "Mac TransferEngine header must be 64 bytes");
static_assert(offsetof(MacWireHeader, event) == 39, "Mac event byte must be at 39");
static_assert(offsetof(MacWireHeader, crc32) == 40, "Mac crc32 must be at 40");

struct MacFrame {
    uint16_t cmd = 0;
    uint32_t fileNameLen = 0;
    uint64_t fileSize = 0;
    uint32_t chunkSize = 0;
    uint32_t chunkCount = 0;
    uint32_t currentChunk = 0;
    uint64_t transSize = 0;
    uint8_t event = 0;
    uint32_t crc32 = 0;
};

static void putBE16(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
static void putBE32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static void putBE64(uint8_t* p, uint64_t v)
{
    putBE32(p, (uint32_t)(v >> 32));
    putBE32(p + 4, (uint32_t)v);
}
static uint16_t getBE16(const uint8_t* p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static uint32_t getBE32(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16)
        | ((uint32_t)p[2] << 8) | p[3];
}
static uint64_t getBE64(const uint8_t* p)
{
    return ((uint64_t)getBE32(p) << 32) | getBE32(p + 4);
}

static void packMacHeader(uint8_t out[64], const MacFrame& f)
{
    memset(out, 0, 64);
    out[0] = 'F'; out[1] = 'T'; out[2] = 0xF1; out[3] = 0x00;
    out[4] = 1;                             // PROTOCOL_VERSION
    putBE16(out + 5, f.cmd);
    putBE32(out + 7, f.fileNameLen);
    putBE64(out + 11, f.fileSize);
    putBE32(out + 19, f.chunkSize);
    putBE32(out + 23, f.chunkCount);
    putBE32(out + 27, f.currentChunk);
    putBE64(out + 31, f.transSize);
    out[39] = f.event;                      // byte 39: event (Mac reserved[0])
    putBE32(out + 40, f.crc32);             // bytes 40..43: CRC32, 0 = skip
}

static bool unpackMacHeader(const uint8_t in[64], MacFrame& f)
{
    if (in[0] != 'F' || in[1] != 'T' || in[2] != 0xF1 || in[3] != 0x00 || in[4] != 1) {
        return false;
    }
    f.cmd = getBE16(in + 5);
    f.fileNameLen = getBE32(in + 7);
    f.fileSize = getBE64(in + 11);
    f.chunkSize = getBE32(in + 19);
    f.chunkCount = getBE32(in + 23);
    f.currentChunk = getBE32(in + 27);
    f.transSize = getBE64(in + 31);
    f.event = in[39];
    f.crc32 = getBE32(in + 40);
    for (int i = 44; i < 64; ++i) {
        if (in[i] != 0) return false;       // remaining reserved bytes must stay zero
    }
    return true;
}

/** Independent IEEE CRC32 used to check the wire bytes against the engine's checksum. */
static uint32_t macCrc32(const std::string& data)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < data.size(); ++i) {
        c ^= static_cast<uint8_t>(data[i]);
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
    }
    return c ^ 0xFFFFFFFFu;
}

/** Moves exactly len bytes with the raw socket calls, without any library help, so
    the test checks the real wire bytes. */
template <typename Ptr, typename Op>
static bool rawTransfer(Ptr p, size_t len, Op op)
{
    while (len > 0) {
        const int chunk = static_cast<int>(len > 0x7fffffff ? 0x7fffffff : len);
        const int n = op(p, chunk);
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

static bool rawSendAll(SOCKET sock, const void* data, size_t len)
{
    return rawTransfer(static_cast<const char*>(data), len,
        [sock](const char* p, int n) { return ::send(sock, p, n, 0); });
}

static bool rawRecvAll(SOCKET sock, void* data, size_t len)
{
    return rawTransfer(static_cast<char*>(data), len,
        [sock](char* p, int n) { return ::recv(sock, p, n, 0); });
}

static void testMacProtocol()
{
    std::cout << "[test] Mac/Transfer wire compatibility" << std::endl;
    const std::string dir = "scadup-mac-" + std::to_string(getpid());
    CHECK(makeDir(dir.c_str()) == 0 || std::ifstream((dir + "/.").c_str()).good());
    std::string payload(300000, '\0');
    for (size_t i = 0; i < payload.size(); ++i) {
        payload[i] = static_cast<char>((i * 31 + 7) & 0xff);
    }
    CHECK(writeFile("mac-out.bin", payload));

    // 1) Mac/Transfer sender -> scadup receiver (64-byte big-endian frames, per-chunk CRC32)
    const unsigned short port = pickFreePort();
    CHECK(port != 0);
    if (port == 0) return;
    {
        EndToEnd server;
        server.setSavePath(dir);
        server.setDiscoveryEnabled(false);
        CHECK(server.setup(port) == 0);
        SOCKET mac = connect("127.0.0.1", port, 3000);
        CHECK(sockValid(mac));
        if (sockValid(mac)) {
            const std::string name = "mac-in.bin";
            MacFrame req;
            req.cmd = 1; req.fileNameLen = (uint32_t)name.size();
            req.fileSize = payload.size(); req.chunkSize = 262144;
            req.chunkCount = 2;
            uint8_t hdr[64];
            packMacHeader(hdr, req);
            CHECK(rawSendAll(mac, hdr, 64));
            CHECK(rawSendAll(mac, name.data(), name.size()));

            uint8_t resp[64];
            CHECK(rawRecvAll(mac, resp, 64));
            MacFrame parsed;
            CHECK(unpackMacHeader(resp, parsed));
            CHECK(parsed.cmd == 2);
            CHECK(parsed.fileSize == payload.size());

            for (uint32_t i = 0; i < 2; ++i) {
                const size_t off = (size_t)i * 262144;
                const size_t n = std::min<size_t>(262144, payload.size() - off);
                const std::string chunk = payload.substr(off, n);
                MacFrame data;
                data.cmd = 3; data.fileSize = payload.size();
                data.chunkSize = 262144; data.chunkCount = 2; data.currentChunk = i;
                data.transSize = (uint64_t)off;
                data.crc32 = macCrc32(chunk);
                packMacHeader(hdr, data);
                CHECK(rawSendAll(mac, hdr, 64));
                CHECK(rawSendAll(mac, chunk.data(), chunk.size()));
            }
            // Mac may leave COMPLETE counters zero; scadup accepts that.
            MacFrame done;
            done.cmd = 4; done.event = 4;
            packMacHeader(hdr, done);
            CHECK(rawSendAll(mac, hdr, 64));
            Close(mac);
        }
        CHECK(waitForFile(dir + "/mac-in.bin", payload.size(), 5000));
        std::string saved;
        if (readFile(dir + "/mac-in.bin", saved)) {
            CHECK(saved == payload);
        }
        std::vector<E2E_EventRecord> events = server.drainEvents();
        CHECK(hasEvent(events, E2E_TRANSFER_COMPLETE));

        // 1b) A corrupted chunk must be rejected and its partial file deleted
        {
            uint8_t hdr[64];
            SOCKET bad = connect("127.0.0.1", port, 3000);
            CHECK(sockValid(bad));
            if (sockValid(bad)) {
                const std::string name = "mac-badcrc.bin";
                const std::string chunk = payload.substr(0, 262144);
                MacFrame req;
                req.cmd = 1; req.fileNameLen = (uint32_t)name.size();
                req.fileSize = payload.size(); req.chunkSize = 262144; req.chunkCount = 2;
                packMacHeader(hdr, req);
                CHECK(rawSendAll(bad, hdr, 64));
                CHECK(rawSendAll(bad, name.data(), name.size()));
                uint8_t resp[64];
                CHECK(rawRecvAll(bad, resp, 64));
                MacFrame data;
                data.cmd = 3; data.fileSize = payload.size();
                data.chunkSize = 262144; data.chunkCount = 2; data.currentChunk = 0;
                data.crc32 = macCrc32(chunk) ^ 1u;
                packMacHeader(hdr, data);
                CHECK(rawSendAll(bad, hdr, 64));
                CHECK(rawSendAll(bad, chunk.data(), chunk.size()));
                Close(bad);
            }
            bool sawCancel = false;
            for (int i = 0; i < 50 && !sawCancel; ++i) {
                if (hasEvent(server.drainEvents(), E2E_TRANSFER_CANCELLED)) sawCancel = true;
                else Wait(50);
            }
            CHECK(sawCancel);
            std::ifstream badFile((dir + "/mac-badcrc.bin").c_str());
            CHECK(!badFile.good());
        }
        server.stopServer();
    }

    // 2) scadup sender -> Mac/Transfer receiver (Mac omits fileSize in CMD_RESPONSE)
    const unsigned short macPort = pickFreePort();
    CHECK(macPort != 0);
    if (macPort != 0) {
        SOCKET listener = INVALID_FD;
        CHECK(makeSocket(listener));
        struct sockaddr_in addr {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(macPort);
        if (sockValid(listener)
            && ::bind(listener, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0
            && ::listen(listener, 1) == 0) {
            std::string received;
            std::thread macPeer([&]() {
                SOCKET fd = ::accept(listener, nullptr, nullptr);
                if (!sockValid(fd)) return;
                uint8_t hdr[64];
                if (!rawRecvAll(fd, hdr, 64)) { Close(fd); return; }
                MacFrame req;
                if (!unpackMacHeader(hdr, req) || req.cmd != 1) { Close(fd); return; }
                std::string name(req.fileNameLen, '\0');
                if (!rawRecvAll(fd, &name[0], name.size())) { Close(fd); return; }
                CHECK(name == "mac-out.bin");
                CHECK(req.fileSize == payload.size());
                CHECK(req.chunkSize == 262144);
                CHECK(req.chunkCount == 2);

                MacFrame resp;
                resp.cmd = 2;
                packMacHeader(hdr, resp);   // fileSize == 0, as Mac may omit it
                if (!rawSendAll(fd, hdr, 64)) { Close(fd); return; }

                for (uint32_t i = 0; i < req.chunkCount; ++i) {
                    if (!rawRecvAll(fd, hdr, 64)) break;
                    MacFrame data;
                    if (!unpackMacHeader(hdr, data) || data.cmd != 3) break;
                    const size_t off = (size_t)data.currentChunk * data.chunkSize;
                    const size_t n = std::min<size_t>(data.chunkSize,
                        req.fileSize > off ? req.fileSize - off : 0);
                    size_t old = received.size();
                    received.resize(old + n);
                    if (!rawRecvAll(fd, &received[old], n)) break;
                    if (data.crc32 != 0) {
                        CHECK(data.crc32 == macCrc32(received.substr(old, n)));
                    }
                }
                if (rawRecvAll(fd, hdr, 64)) {
                    MacFrame done;
                    CHECK(unpackMacHeader(hdr, done));
                    CHECK(done.cmd == 4);
                    CHECK(done.transSize == payload.size());
                    CHECK(done.event == 4);
                }
                Close(fd);
            });
            EndToEnd client;
            client.setDiscoveryEnabled(false);
            CHECK(client.setup("127.0.0.1", macPort) == 0);
            CHECK(client.postLocalFile("mac-out.bin") == 0);
            macPeer.join();
            CHECK(received == payload);
        }
        Close(listener);
    }

    // 3) Discovery: Mac-style beacon "<MAGIC> <version> <tcpPort>\n" over UDP 8801.
    //    Use unicast to 127.0.0.1: containers block UDP broadcast; the listener
    //    answers with the same wire format.
    {
        SOCKET macUdp = ::socket(AF_INET, SOCK_DGRAM, 0);
        CHECK(sockValid(macUdp));
        struct sockaddr_in addr = loopbackAddr(0);
        if (sockValid(macUdp)
            && ::bind(macUdp, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
            // The timeout is a timeval on POSIX and a millisecond count on Windows
            scadup_setRecvTimeout(macUdp, 500);
            const unsigned short beaconPort = pickFreePort();
            EndToEnd beacon;
            beacon.setDiscoveryEnabled(true);
            CHECK(beacon.setup(beaconPort) == 0);
            const int discRc = beacon.startDiscovery();
            if (discRc == E2E_OK && FileMsgSocket::resolveLocalIP() != "127.0.0.1") {
                struct sockaddr_in dst {};
                dst.sin_family = AF_INET;
                dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                dst.sin_port = htons(8801);
                const std::string macBeacon = "FTF-DISCOVER 1 9876\n";
                CHECK(::sendto(macUdp, macBeacon.data(), (int)macBeacon.size(), 0,
                    reinterpret_cast<struct sockaddr*>(&dst), sizeof(dst))
                    == (int)macBeacon.size());
                bool sawPeer = false;
                for (int i = 0; i < 20 && !sawPeer; ++i) {
                    std::vector<E2E_DiscoveredPeer> peers = beacon.discoveredPeers();
                    for (size_t j = 0; j < peers.size(); ++j) {
                        if (peers[j].ip == "127.0.0.1" && peers[j].port == 9876) sawPeer = true;
                    }
                    if (!sawPeer) Wait(100);
                }
                CHECK(sawPeer);
                char reply[256];
                const std::string expected = "FTF-DISCOVER 1 " + std::to_string(beaconPort) + "\n";
                bool sawReply = false;
                for (int i = 0; i < 10 && !sawReply; ++i) {
                    ssize_t n = ::recvfrom(macUdp, reply, (int)sizeof(reply) - 1, 0, nullptr, nullptr);
                    if (n > 0) {
                        reply[n] = '\0';
                        if (std::string(reply) == expected) sawReply = true;
                    }
                }
                CHECK(sawReply);
                beacon.stopServer();
            } else {
                CHECK(discRc == E2E_OK || discRc == E2E_ERR_SETUP);
            }
            beacon.cancelDiscovery();
        }
        Close(macUdp);
    }

    std::remove("mac-out.bin");
    std::remove((dir + "/mac-in.bin").c_str());
    removeDir(dir.c_str());
}

int main()
{
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    testFileUtils();
    testPubSub();
    testEndToEnd();
    testMacProtocol();

    std::cout << "functional: " << (g_checks - g_failures) << "/" << g_checks << " checks passed"
        << std::endl;
    if (g_failures != 0) {
        std::cerr << "functional: FAILED (" << g_failures << " failures)" << std::endl;
        return 1;
    }
    std::cout << "functional: OK" << std::endl;
    return 0;
}
