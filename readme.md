# Scadup

**S**hare **c**ommand **a**nd **d**ata under _`scadup`_ **p**roxy

A lightweight Pub/Sub message broker system.

[![CI](https://github.com/tsymiar/scadup/actions/workflows/cmake-multi-platform.yml/badge.svg)](https://github.com/tsymiar/scadup/actions/workflows/cmake-multi-platform.yml)

## Quick Start

```bash
./make.sh                                   # builds build/test/scadup.exe + target/lib/libscadup.*, then smoke tests

./build/test/scadup.exe 1                   # broker (blocks)
./build/test/scadup.exe 2 1234              # subscriber on topic 0x1234
./build/test/scadup.exe 3 1234 "Hello!"     # publish (broadcast)
./build/test/scadup.exe 3 1234 -f file.txt  # publish file content
./build/test/scadup.exe 3 1234 "Hi" 0x050010ac   # publish to one subscriber

./build/test/scadup.exe 4 server 8800              # brokerless e2e server (blocks)
./build/test/scadup.exe 5 192.168.1.100:8800 push a.zip  # push a file directly
./build/test/scadup.exe 6 discover 5               # listen for LAN beacons for 5s
./build/test/scadup.exe 7 192.168.1.100:8800 exchange a.zip 60 8800  # push to Mac, then wait for its push
```

For Mac/Transfer interoperability, mode 7 starts the local receiver on the last
argument (default 8800), pushes `a.zip` to the Mac endpoint, then keeps receiving
for the given seconds. Mode 4 alone is enough when only the Mac pushes to this
host; mode 5 alone is enough when only this host pushes to the Mac. Discovery
(mode 6) prints `ip:port` beacons from the Mac if it is advertising.

The tool reads `scadup.cfg` from the working directory and falls back to `127.0.0.1:9999`
per missing key. The build copies it to `build/test/`, so run the tool from there — on
Windows the Release layout nests the binary one level deeper in `build/test/Release/`.

## Architecture

```
Publisher ──┐            ┌─── Subscriber
Publisher ──┼──▶ Broker──┼─── Subscriber
Publisher ──┘            └─── Subscriber
setup() / publish()       setup() / subscribe(topic, cb) → cb(Message)
```

![architecture](doc/architecture.svg)

### Wire protocol

Framing is `[Header][status][content]`, with `Header::size` covering all of it:

```
struct Header { rsvp, cmd, flag, size, topic, ssid, dst }
```

| `cmd` | Direction | Meaning |
| :---- | :-------- | :------ |
| `CMD_DATA` `0x00` | both | carries a payload (publish / re-subscribe) |
| `CMD_ACK` `0x01` | broker → publisher | delivered, `size` holds the count |
| `CMD_ERROR` `0xee` | broker → publisher | unicast matched no subscriber |
| `CMD_KEEPALIVE` `0x10` | subscriber → broker | liveness tick, every 300 ms |
| `CMD_QUIT` `0xff` | both | orderly close |

`ssid` is the session id the broker assigns at accept time (`port | key | ip`); the peer
echoes it in its registration header. Reads are exact-length, so a truncated frame is
detected and the connection dropped instead of desynchronising the stream.

## Core API

```cpp
// Broker
Broker::instance().setup(9999);
Broker::instance().broker();   // blocks until exit()

// Subscriber
Subscriber sub;
sub.setup("192.168.1.100", 9999);
sub.subscribe(0x1234, [](const Message& msg) {
    printf("%s\n", msg.payload.content);
});

// Publisher: setup() once, publish() as often as needed
Publisher pub;
pub.setup("192.168.1.100", 9999);
pub.publish(0x1234, "message");
```

A payload may be up to `MAX_PAYLOAD` (4 MB) and may contain zeros: `content` is
NUL-terminated, so read `msg.payload.length` bytes from it instead of relying on
`strlen()`.

`subscribe()` blocks until `quit()` or the static `exit()` stops it; drop the callback and
the message is only logged. `setup()` retries a broker that does not answer — `Subscriber`
for ~13 s, `Publisher` for three attempts — and returns negative once it gives up.

## End-to-end API (brokerless P2P)

`endtoend.h` exposes a **point-to-point** file-transfer API. It does not use the
Pub/Sub broker at all: one endpoint listens on TCP, the other connects to it.
The backend is the C++11 FTF engine vendored in `src/transfer/FileMsgSocket.{h,cpp}`,
which is wire-compatible with `MyAutomatic/LinxSrvc/Mac/Transfer` and the
Device2Device Android implementation. Files are streamed in 256 KiB chunks with a
64-byte big-endian header; default ports are TCP 8800 and UDP 8801 for LAN beacons.
A small socket compatibility layer supports both POSIX and Winsock, so the same
API works on Linux, macOS, Android and Windows.

```cpp
#include <endtoend.h>

static void printEvents(Scadup::EndToEnd& endpoint) {
    for (const auto& ev : endpoint.drainEvents()) {
        printf("event=%u %llu/%llu %s\n", ev.event,
               (unsigned long long)ev.current, (unsigned long long)ev.total,
               ev.detail.c_str());
    }
}

// Receiver side: listen and accept incoming files.
Scadup::EndToEnd server;
server.setSavePath("./incoming");
server.setup(8800);
// ... keep the process alive, periodically printEvents(server), then server.stopServer()

// Sender side: connect and push a file.
Scadup::EndToEnd client;
client.setup("192.168.1.100", 8800);
client.postLocalFile("archive.zip");
printEvents(client);
client.quit();
```

`startDiscovery()` listens for `FTF-DISCOVER` beacons over UDP, `discoveredPeers()`
returns a snapshot of them, and `setDiscoveryCallback()` delivers each as `(ip, port)`;
file data travels over TCP. `cancelTransfer()` stops at the next chunk boundary,
`deletePartialFile()` removes a partial file on the peer, `interrupt()` shuts down
without joining (safe on a UI thread), and `transferCurrent()` / `transferTotal()`
report progress.

`postLocalFile()` pushes; `requestFile(ip, port, fileName)` pulls, with
`setPullPathResolver()` resolving inbox misses against public directories.

The 64-byte FTF header keeps the event code at byte 39 and the Mac/Transfer `crc32`
field at bytes 40–43 (0 = skip, for legacy peers); every `CMD_DATA` chunk carries an
IEEE CRC32 verified before writing. `CMD_RESPONSE`, `CMD_DATA` and `CMD_COMPLETE`
tolerate omitted `fileSize`/`transSize` (0) from Mac peers, and repeated names get
`-1`, `-2`, ... before the extension. `test/functional.cpp` checks both directions
and the discovery beacon against an independent big-endian encoder.

## One-to-one (unicast)

`dst == 0` (default) broadcasts to every subscriber of the topic; anything else targets a
single subscriber, either by the id it registered or by the ssid the broker assigned it:

```cpp
pub.publish(0x1234, "just for you", 0x050010ac); // by id: 172.16.0.5, as inet_addr() packs it
pub.publish(0x1234, "just for you", sub.ssid()); // by ssid
```

`setup()` registers the local address of the connection as the subscriber's id
(`Subscriber::dstId()`), which is the address the broker sees for that peer — in network
byte order, i.e. the value `inet_addr()` returns for its IP; pass `dstId` to
`subscribe()` to register anything else. `publish()` returns the bytes written
and `delivered()` reports how many subscribers were reached; the broker answers
`CMD_ERROR` when a unicast target matches nobody.

## Relay model

* One thread per connection, so a slow or stuck peer cannot block the accept loop or
  other peers.
* The first header a peer sends is a registration handshake: it must echo the ssid the
  broker assigned at accept time and declare `PUBLISHER` or `SUBSCRIBER`. The handshake
  runs on the peer's own thread, so a peer that never registers is dropped after 3 s
  without stalling `accept()` for other connections. Afterwards the handler tolerates idle
  timeouts, so a live connection is never dropped for being quiet.
* Publisher connections are persistent — `quit()` or the destructor closes them.
* Framing is `[Header][status][content]`, with `Header::size` covering all of it. Reads
  are exact-length, so a truncated frame is detected and dropped instead of
  desynchronising the stream.
* Writes to a subscriber are serialised by a per-peer lock and never by a global one, so
  different subscribers are written to concurrently. A peer that stops reading is dropped
  after a send timeout rather than blocking a publisher.
* Subscribers do not poll: `recv()` blocks until a whole message arrives.
* Callbacks run on a per-subscriber pool of three threads, so a slow callback cannot stall
  the receive loop or another subscriber. Messages are copied before they are queued, so
  they outlive the loop that read them. Several `Subscriber` objects can coexist in one
  process; the static `exit()` wakes all of them.

## Lifecycle

* `broker()` returns `0` on a normal exit and `-1` only when the listening socket itself
  is gone. A single failed `accept()` — a peer that aborted the handshake, a transient
  `EMFILE` — is logged and retried, so one bad connection cannot silently stop the broker.
* `exit()` closes the peer sockets and the listener. Call it from a thread other than the
  one running `broker()`; the accept loop is written to survive the listener being closed
  underneath it, and polls with a 200 ms `select()` timeout so it returns within ~200 ms.
* Restart is supported: `setup()` → `exit()` → `setup()` on the same port works because
  the listening socket sets `SO_REUSEADDR`. That option is POSIX only — on Windows it
  also acts as `SO_REUSEPORT` and would let another process take over the port.
* `Subscriber::setup()` clears the global flags left by the previous round (`s_exit` and
  the global abandon flag), so one process can run several subscribe → stop → subscribe
  sessions. Stop and start must not overlap: let `quit()` / `exit()` finish first.

## Configuration

The library takes the broker address as an argument, so it reads no config file —
`scadup.cfg` belongs to the test tool in [`test`](test), which looks for it in the
working directory:

```ini
IP=192.168.1.100
PORT=9999
```

A missing key falls back to `127.0.0.1` / `9999`.

## Build

```bash
./make.sh                                        # Linux / macOS: build + smoke + functional test
make.bat                                         # Windows: build + smoke + functional test
cmake -DANDROID=1 -DANDROID_ABI=arm64-v8a ..     # Android
```

Windows builds in Release, so with the Visual Studio generator the tool lands at
`build\test\Release\scadup.exe` (Ninja puts it directly in `build\test\`). Either way
the library is `target/lib/libscadup.*` and its headers are copied to `target/include`.
Windows has no rpath, so the build copies `scadup.dll` next to the executables —
without it the loader would not find the library — and publishes the DLL and its
import library to `target/lib` as well.

Both scripts end with the smoke test in [`ci`](ci) and the C++ API functional test
[`test/functional.cpp`](test/functional.cpp) (registered with CTest as `functional`, so
`ctest --output-on-failure` runs it standalone). The smoke test uses a private loopback
port and working directory (so the repo's `scadup.cfg` cannot redirect it) to verify a
broadcast and a unicast publish, plus a brokerless e2e server accepting a pushed file.
The functional test covers binary/large payloads, unicast by id and ssid, multiple
concurrent subscribers, broker restart, static `exit()`, empty/duplicate/multi-chunk e2e
transfers and discovery.

CI runs the same entry points on Linux (gcc + clang), macOS and Windows —
[GitHub Actions](.github/workflows/cmake-multi-platform.yml) and
[Azure Pipelines](azure-pipelines.yml) — so the round trip is verified on every platform.
The GitHub workflow splits them into separate steps (`Configure and build`, `Check the
published artifacts`, `Smoke test`, `Functional tests`, plus `Check the runtime layout`
on Windows), so a failure names the phase that broke instead of hiding behind one
build step.

For Windows the build links `ws2_32` and `iphlpapi` automatically. Winsock is started once
per process with reference counting (`Scadup::makeSocket` and the E2E engine); the Pub/Sub
layer uses `sockValid()` / `INVALID_FD` and `SOCK_ERRNO` + `sockError()`, while the E2E layer
uses `src/transfer/SocketCompat.h` to map sockets, `poll`, non-blocking IO, `getifaddrs`
and error text to Winsock.

## Usage

The build publishes `scadup.h`, `endtoend.h`, `logging.h` and `fileutil.h` into
`target/include`, so a consumer only needs `#include <scadup.h>` / `<endtoend.h>`
and a link against the library.

* Test case: [test](test)
* Example project: [Device2Device](https://github.com/tsymiar/Device2Device/tree/main/app/src/main/cpp)
