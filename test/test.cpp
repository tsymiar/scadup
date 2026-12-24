#include <scadup.h>
#include <endtoend.h>
#include <logging.h>
#include <fileutil.h>
#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <set>
#include <string>
#ifndef _WIN32
#include <csignal>
#endif

using namespace std;
using namespace Scadup;

extern const char* GET_FLAG(Scadup::G_ScaFlag x);

static bool parseUInt(const string& text, unsigned long long& out, int base)
{
    if (text.empty()) return false;
    errno = 0;
    char* end = nullptr;
    unsigned long long v = strtoull(text.c_str(), &end, base);
    if (errno != 0 || end == text.c_str() || *end != '\0') return false;
    out = v;
    return true;
}

static void usage()
{
    cout << "Usage:" << endl
        << "1                         -- run as broker" << endl
        << "2 [topic] [dst]           -- run as subscriber (dst: one-to-one id, default: local IP)" << endl
        << "3 [topic] [payload] [dst] -- run as publisher messaging to broker (dst empty = broadcast)" << endl
        << "3 [topic] [-f [filename]] -- run as publisher send file content" << endl
        << "4 server [port]           -- run brokerless e2e server (default 8800)" << endl
        << "5 [ip:port] push [file]   -- push a file directly to an e2e server" << endl
        << "6 discover [seconds]      -- listen for e2e LAN beacons (default 5s)" << endl
        << "7 [ip:port] exchange [file] [seconds] [local-port] -- push to Mac and wait for its push" << endl;
    exit(1);
}

static void reportEvents(EndToEnd& e2e)
{
    for (const auto& ev : e2e.drainEvents()) {
        cout << "e2e event=" << ev.event << " " << ev.current << "/" << ev.total
            << " " << ev.detail << endl;
    }
}

static bool parsePortArg(const string& text, uint16_t& port)
{
    unsigned long long v = 0;
    if (!parseUInt(text, v, 10) || v == 0 || v > numeric_limits<uint16_t>::max()) {
        return false;
    }
    port = static_cast<uint16_t>(v);
    return true;
}

/** Reads the optional one-to-one destination id from an argument */
static bool parseDstArg(int argc, char** argv, int index, uint64_t& dst)
{
    dst = 0;
    if (argc <= index) return true;
    unsigned long long v = 0;
    if (!parseUInt(argv[index], v, 0)) {
        cout << "invalid dst: " << argv[index] << endl;
        return false;
    }
    dst = v;
    return true;
}

/** Reads the optional seconds argument, bounded to 1..3600 */
static bool parseSecondsArg(int argc, char** argv, int index, unsigned long long fallback,
                             int& seconds)
{
    unsigned long long v = fallback;
    if (argc > index && (!parseUInt(argv[index], v, 10) || v == 0 || v > 3600))
        return false;
    seconds = static_cast<int>(v);
    return true;
}

static bool parseEndpoint(const string& text, string& ip, uint16_t& port)
{
    ip = text;
    port = EndToEnd::defaultPort();
    const size_t colon = text.rfind(':');
    if (colon == string::npos) {
        return !ip.empty();
    }
    ip = text.substr(0, colon);
    if (ip.empty() || colon + 1 >= text.size()) {
        return false;
    }
    return parsePortArg(text.substr(colon + 1), port);
}

int main(int argc, char* argv[])
{
#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
#endif
    unsigned long long cmdValue = 0;
    if (argc <= 1 || !parseUInt(argv[1], cmdValue, 10) || cmdValue > 7) {
        usage();
    }
    const int cmd = static_cast<int>(cmdValue);
    G_ScaFlag flag =
        (cmd == 1 ? BROKER :
            (cmd == 2 ? SUBSCRIBER :
                (cmd == 3 ? PUBLISHER : NONE)));
    string IP = "";
    unsigned short PORT = 0;
    string content = FileUtils::instance()->getStrFile2string("scadup.cfg");
    if (!content.empty()) {
        IP = FileUtils::instance()->getVariable(content, "IP");
        unsigned long long portValue = 0;
        if (parseUInt(FileUtils::instance()->getVariable(content, "PORT"), portValue, 10)
            && portValue > 0 && portValue <= numeric_limits<unsigned short>::max()) {
            PORT = static_cast<unsigned short>(portValue);
        }
    }
    if (IP.empty()) {
        IP = "127.0.0.1";
        cout << "IP is null when parse 'scadup.cfg', set default IP: " << IP << endl;
    }
    if (PORT == 0) {
        PORT = 9999;
        cout << "PORT is null when parse 'scadup.cfg', set default PORT: " << PORT << endl;
    }
    cout << argv[0] << ": " << (cmd >= 4 && cmd <= 7 ? "EndToEnd" : GET_FLAG(flag))
        << " test start." << endl;
    uint32_t topic = 0x1234;
    if ((cmd == 2 || cmd == 3) && argc > 2) {
        unsigned long long v = 0;
        if (!parseUInt(argv[2], v, 16) || v > numeric_limits<uint32_t>::max()) {
            cout << "invalid topic: " << argv[2] << endl;
            return 1;
        }
        topic = static_cast<uint32_t>(v);
    }
    string message = "a123+/";
    unique_ptr<EndToEnd> e2e;
    if (cmd >= 4 && cmd <= 7) {
        e2e.reset(new EndToEnd());
        e2e->setSavePath(".");
        e2e->setBackoffEnabled(false);
    }
    int state = 0;
    switch (cmd) {
    case 1: {
        Broker broker;
        state = broker.setup(PORT);
        if (state == 0)
            state = broker.broker();
        break;
    }
    case 2: {
        Subscriber subscriber;
        state = subscriber.setup(IP.c_str(), PORT);
        if (state == 0) {
            uint64_t dst = 0;
            if (!parseDstArg(argc, argv, 3, dst)) return 1;
            cout << "subscriber ssid=0x" << hex << subscriber.ssid()
                << ", one-to-one id=0x" << subscriber.dstId() << dec << endl;
            state = static_cast<int>(subscriber.subscribe(topic, nullptr, dst));
        }
        break;
    }
    case 3: {
        Publisher publisher;
        state = publisher.setup(IP.c_str(), PORT);
        if (state < 0) break;
        if (argc > 4 && string(argv[3]) == "-f") {
            message = argv[4];
            state = publisher.publish(topic, FileUtils::instance()->GetFileStringContent(message));
        } else {
            if (argc >= 4) {
                message = string(argv[3]);
            }
            uint64_t dst = 0;
            if (!parseDstArg(argc, argv, 4, dst)) return 1;
            state = publisher.publish(topic, message, dst);
        }
        if (state > 0 && publisher.delivered() >= 0) {
            cout << "delivered to " << publisher.delivered() << " subscriber(s)" << endl;
        }
        break;
    }
    case 4: {
        if (argc <= 2 || string(argv[2]) != "server") {
            state = E2E_ERR_INVALID_ARG;
            break;
        }
        uint16_t port = EndToEnd::defaultPort();
        if (argc > 3 && !parsePortArg(argv[3], port)) {
            state = E2E_ERR_INVALID_ARG;
            break;
        }
        state = e2e->setup(port);
        if (state == 0) {
            cout << "e2e server listening on " << port << endl;
            while (e2e->isServerRunning()) {
                Wait(1000);
                reportEvents(*e2e);
            }
        }
        e2e->stopServer();
        break;
    }
    case 5: {
        if (argc <= 4 || string(argv[3]) != "push") {
            state = E2E_ERR_INVALID_ARG;
            break;
        }
        string ip;
        uint16_t port = EndToEnd::defaultPort();
        if (!parseEndpoint(argv[2], ip, port)) {
            state = E2E_ERR_INVALID_ARG;
            break;
        }
        state = e2e->setup(ip.c_str(), port);
        if (state == 0) state = e2e->postLocalFile(argv[4]);
        reportEvents(*e2e);
        e2e->quit();
        break;
    }
    case 6: {
        if (argc <= 2 || string(argv[2]) != "discover") {
            state = E2E_ERR_INVALID_ARG;
            break;
        }
        int seconds = 5;
        if (!parseSecondsArg(argc, argv, 3, 5, seconds)) {
            state = E2E_ERR_INVALID_ARG;
            break;
        }
        state = e2e->startDiscovery();
        if (state == 0) {
            set<string> reported;
            for (int i = 0; i < seconds && state == 0; ++i) {
                Wait(1000);
                reportEvents(*e2e);
                for (const auto& peer : e2e->discoveredPeers()) {
                    const string key = peer.ip + ":" + to_string(peer.port);
                    if (reported.insert(key).second) {
                        cout << "e2e discovered " << key << endl;
                    }
                }
            }
        }
        e2e->cancelDiscovery();
        break;
    }
    case 7: {
        if (argc <= 4 || string(argv[3]) != "exchange") {
            state = E2E_ERR_INVALID_ARG;
            break;
        }
        string ip;
        uint16_t peerPort = EndToEnd::defaultPort();
        if (!parseEndpoint(argv[2], ip, peerPort)) {
            state = E2E_ERR_INVALID_ARG;
            break;
        }
        int seconds = 30;
        if (!parseSecondsArg(argc, argv, 5, 30, seconds)) {
            state = E2E_ERR_INVALID_ARG;
            break;
        }
        uint16_t localPort = EndToEnd::defaultPort();
        if (argc > 6 && !parsePortArg(argv[6], localPort)) {
            state = E2E_ERR_INVALID_ARG;
            break;
        }

        state = e2e->setup(localPort);
        if (state == 0) {
            cout << "e2e exchange server on " << localPort
                << ", peer " << ip << ":" << peerPort << endl;
            state = e2e->setup(ip.c_str(), peerPort);
            if (state == 0) {
                state = e2e->postLocalFile(argv[4]);
                reportEvents(*e2e);
                e2e->quit();
            }
            if (state == 0) {
                for (int i = 0; i < seconds; ++i) {
                    Wait(1000);
                    reportEvents(*e2e);
                }
            }
        }
        e2e->stopServer();
        break;
    }
    default:
        cout << "cmd [" << cmd << "] not implements." << endl;
        break;
    }
    cout << argv[0] << ": " << state << endl;
    return state == 0 ? 0 : 1;
}
