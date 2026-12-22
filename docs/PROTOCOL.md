# BorrowLink Protocol

Version: draft-2

Date: 2026-08-20

Status: draft. The wire format can still change before version 1. What this repository implements so far is listed in the
[README](../README.md#status). A Traditional Chinese version is in [PROTOCOL.zh-TW.md](PROTOCOL.zh-TW.md); when the two differ, this
English text is the one that counts.

BorrowLink lets an ESP32 device borrow the network of a trusted Host nearby, or exchange short messages through that Host.
A Host can be macOS, Linux, an iPhone, Android, or a gateway with the same abilities.

BorrowLink is an application-layer proxy protocol, not an IP bridge. The ESP32 does not get an IP address on the Host's
network; the Host carries HTTP, HTTPS, WebSocket or other upstream traffic over its own connection.

This document is the single source of truth for the wire format, the meaning of the states and the platform boundary.
draft-2 has not been published as a stable version, so there is no compatibility promise for the constants and formats of draft-1.

---

## 1. Goals and non-goals

### 1.1 Goals

- One pure C core that an ESP32, other MCUs and a Host can all reuse.
- Discovery by advertising and data transfer over a connection do not depend on each other.
- Reliable or low-latency delivery is chosen by need; not every packet pays for the most complete mode.
- Support a bounded request-response, a long-lived two-way stream, and small messages.
- With a subscription, a low-power connection can be kept; without any need, BLE can be switched off completely.
- All buffers, state, time and random numbers are supplied by the caller.

### 1.2 Non-goals

- v1 is not an IP bridge, NAT or virtual network card.
- v1 has no mesh of its own, no routing table, no neighbour discovery and no flooding.
- v1 does not guarantee hard real-time deadlines.
- v1 does not support several parallel sessions on one GATT link.
- v1 does not put sensitive data or application payload into advertising.

---

## 2. Roles and two independent planes

The ESP32 Share Client is the GAP peripheral and the GATT server. The Host is the GAP central and the GATT client.

BorrowLink has two independent planes:

~~~text
Beacon plane
  OFF / DISCOVERY / ANNOUNCE

Link plane
  DISCONNECTED / CONNECTED_IDLE / ACTIVE
~~~

The Beacon plane is for discovery and hints. The Link plane is for reliable or low-latency data. A connection does not mean
that advertising has stopped; whether both can run at once is decided by the ESP-IDF adapter from what the SoC can do. When
they cannot, the adapter may alternate between them, but must not change the wire format.

---

## 3. Power and advertising policy

The advertising policy is a stored setting:

| Policy | Behaviour |
|---|---|
| DISABLED | Send no BorrowLink advertising at all |
| ON_DEMAND | Advertise only for an operation, a message waiting to be sent, or a local trigger |
| ENABLED | Allow periodic presence and on-demand advertising |

DISABLED does not break an existing GATT connection. After a disconnect the Host cannot find the device over BLE any more, so a
product must offer at least one local way back: a physical button, a set-up window at boot, or a timed advertising window.

The Link plane uses three states:

| State | Behaviour |
|---|---|
| DISCONNECTED | No GATT link |
| CONNECTED_IDLE | Keep the connection with a longer connection interval and peripheral latency |
| ACTIVE | There is data to move; ask for a shorter interval and low latency |

Without a subscription, a session or mailbox work, a product may disconnect and switch BLE off. With an active subscription,
prefer to stay in CONNECTED_IDLE; when the Host or the hardware refuses the low-power parameters, the adapter may fall back to
reconnecting periodically.

The connection interval, peripheral latency, supervision timeout, advertising interval and number of repeats are calibration
values of a board, not protocol constants. The values really used must be measured for each board and each Host.

The core only outputs abstract actions:

~~~text
SET_BEACON_OFF
SET_DISCOVERY_BEACON
EMIT_ANNOUNCEMENT
SET_LINK_IDLE
SET_LINK_ACTIVE
DISCONNECT
~~~

Of these the reference core outputs SET_LINK_IDLE and DISCONNECT today. The beacon and announcement actions and SET_LINK_ACTIVE
are not implemented yet: an adapter that needs them decides by itself.

NVS, the BLE controller and connection parameter updates belong to the ESP-IDF adapter.

---

## 4. Discovery advertising

BorrowLink uses BLE legacy advertising. Legacy advertising is the common minimum of v1; an adapter may use extended
advertising in addition, but interoperability must not depend on it.

The primary advertisement must contain the BorrowLink Service UUID, so that a Host can scan with a UUID filter. A 128-bit UUID
already takes most of the legacy payload, so the 6-byte Beacon Data goes into the 128-bit Service Data AD structure of the scan
response; the local name is not repeated.

The scan response can be missing because of a Host's background limits, a passive scan or a lost packet. Beacon Data is therefore
only a hint for optimisation: a Host may connect on the Service UUID alone, and HELLO is the authority for profile, xid and
delivery.

Beacon Data is always 6 bytes, not counting the 128-bit Service UUID that the Service Data AD structure repeats. All multi-byte
integers use network byte order (big-endian).

| Offset | Field | Size | Description |
|---|---|---:|---|
| 0 | version | 1 | 0x01 for this document |
| 1 | profile | 1 | The session profile that is expected |
| 2 | xid | 2 | Non-zero operation ID |
| 4 | attempt | 1 | Number of the attempt for the same xid, starting at 0 |
| 5 | flags | 1 | Hints about advertising and session |

profile:

| Value | Profile |
|---:|---|
| 0x00 | Presence, no session waiting |
| 0x01 | HTTP exchange |
| 0x02 | Opaque stream |
| 0x03 | Message broker |
| 0x04–0xFF | Reserved |

flags:

| Bit | Name | Description |
|---:|---|---|
| 0 | REALTIME_REQUESTED | Low-latency delivery that may lose data is wanted |
| 1 | ANNOUNCEMENT | A best-effort hint; it does not mean that data has been delivered reliably |
| 2 | KEEP_CONNECTED | Return to CONNECTED_IDLE after the session |
| 3–7 | Reserved | The sender sets them to 0; the receiver ignores them |

Presence uses profile 0x00, xid 0 and attempt 0. For any other operation the xid must come from the caller's random source and
must stay the same through one series of retries.

Golden vector of the Beacon Data for HTTP, xid 0x1234, attempt 0, RELIABLE:

~~~text
01 01 12 34 00 00
~~~

A Host that does not know the version does not connect. A Host that does not know the profile may ignore the advertising, or
connect and answer UNSUPPORTED_PROFILE explicitly.

DISCOVERY is a connectable advertisement. ANNOUNCEMENT may be non-connectable; when data waits for the Host to collect it, the
device must still open a DISCOVERY window. The advertising payload never contains a token, a URL, a node ID or application data.

Advertising is neither encrypted nor authenticated. It may only trigger a scan, a connection or a hint in a UI. Every operation
that needs permission must wait until a bonded, encrypted GATT link exists.

The first Host that completes a secure connection and accepts the xid gets the operation. After a failure the device increases
attempt according to product policy and advertises again. A Host that has just failed with the same device and xid should delay
its answer to the next attempts, so that another Host gets a chance.

---

## 5. Identity and security

### 5.1 Link security

- Accept only Hosts that are bonded.
- Use LE Secure Connections and encrypted characteristic permissions.
- The first pairing must go through a confirmation by a person who is present; the product supplies it.
- A connection that is not encrypted, not bonded or has the wrong identity is ended at once.

A Host that proxies HTTPS can see the URL, headers, body and bearer token. BorrowLink's bonding protects the BLE hop; it does not
give end-to-end confidentiality from the device to the final server.

### 5.2 Node identity

Every BorrowLink endpoint generates a non-zero 64-bit node_id when it is provisioned and stores it. The node_id identifies the
subscriptions and the source of messages at the Host's broker; it is not a secret and does not replace bonding.

The node_id is not advertised. A Host first recognises advertising by the identity of the bonded peripheral that its platform
provides. After the first secure pairing the Host ties the node_id to that bond; the node_id in later HELLO or ACCEPT frames must
match. A Host that finds a bond/node_id mismatch or a node_id conflict must refuse, and must ask for provisioning again.

---

## 6. GATT service

BorrowLink uses one custom service and three characteristics, each with a single purpose:

| Item | UUID | Properties |
|---|---|---|
| BorrowLink Service | 8767BAC8-7F7D-4DFA-AAE2-F24E1785091E | — |
| Control | 2558681A-40D2-4932-90BC-1DD18B5871EC | Indicate, Write |
| Reliable Data | B809C14E-36ED-4D47-8DF7-6DA79E181B19 | Indicate, Write |
| Realtime Data | C4F31099-2DFA-452A-8024-5F8F7C885E4F | Notify, Write Without Response |

All characteristics require encrypted access. Separate characteristics add nothing to the wire overhead of a frame, and avoid that
different Hosts choose Notify or Indicate differently for the same CCCD.

Direction and characteristic:

| Frame | ESP32 → Host | Host → ESP32 |
|---|---|---|
| HELLO, ACCEPT, STATUS, RESET | Control Indicate | Control Write With Response |
| RELIABLE DATA | Reliable Data Indicate | Reliable Data Write With Response |
| REALTIME DATA | Realtime Data Notify | Realtime Data Write Without Response |

After connecting and discovering the service, the Host first subscribes to the Control and Reliable Data indications. When the
advertising asked for REALTIME it then subscribes to the Realtime Data notification; this lets the responder downgrade to RELIABLE
safely. The device must not send HELLO before it has received the event that the Control subscription is ready. After ACCEPT has
selected the delivery, both sides use only the matching Data characteristic until the session ends.

---

## 7. Frame format

Each GATT characteristic value carries exactly one BorrowLink frame:

| Offset | Field | Size | Description |
|---|---|---:|---|
| 0 | seq | 2 | Separate for each session and each direction, starts at 0, modulo 65536 |
| 2 | opcode | 1 | Frame type |
| 3 | payload | remaining | Content that depends on the opcode |

The payload limit is ATT_MTU - 6: the ATT header takes 3 bytes and the BorrowLink frame header takes 3 bytes.

opcode:

| Value | Name | Description |
|---:|---|---|
| 0x00 | DATA | Part of a logical message |
| 0x01 | DATA_END_MESSAGE | A logical message ends after the payload |
| 0x02 | DATA_END_STREAM | This direction closes after the payload |
| 0x03 | DATA_END_MESSAGE_STREAM | Ends the message and this direction together |
| 0x10 | HELLO | Start a session |
| 0x11 | ACCEPT | Accept a session |
| 0x12 | STATUS | A state that does not end the session |
| 0x13 | RESET | End the session |
| 0x14–0xFF | Reserved | Answered with RESET: UNSUPPORTED_OPCODE |

seq covers every frame. A RELIABLE session sends RESET at once when a seq is not consecutive. A REALTIME session may accept a jump
forward and report the gap; repeated or old frames are dropped.

A logical message may span several DATA frames. The core must encode and decode as a stream and must not require the caller to
assemble a complete request, response or message first.

The Control characteristic accepts only HELLO, ACCEPT, STATUS and RESET. A Data characteristic accepts only the DATA family of
opcodes. A frame sent to the wrong characteristic is answered at once with RESET: PROTOCOL_ERROR.

---

## 8. Session handshake and life cycle

Either endpoint may send HELLO on an idle link. v1 allows one session at a time. When the ESP32 and the Host send HELLO at the same
time, the session started by the ESP32 has priority; the Host cancels its own HELLO and tries again later.

The HELLO payload is always 15 bytes:

| Field | Size |
|---|---:|
| version | 1 |
| profile | 1 |
| requested_delivery | 1 |
| xid | 2 |
| initiator_node_id | 8 |
| max_rx_payload | 2 |

The ACCEPT payload is always 14 bytes:

| Field | Size |
|---|---:|
| version | 1 |
| selected_delivery | 1 |
| xid | 2 |
| responder_node_id | 8 |
| max_rx_payload | 2 |

requested_delivery:

| Value | Name |
|---:|---|
| 0x00 | RELIABLE |
| 0x01 | REALTIME |

The responder may downgrade REALTIME to RELIABLE, but may not upgrade in the other direction. max_rx_payload does not include the
3-byte frame header and must not be larger than the current ATT_MTU - 6. Each direction uses the value the other side announced.

The HTTP profile allows only RELIABLE. The Opaque stream defaults to RELIABLE; REALTIME is allowed only when the layer above
explicitly accepts gaps. The Message broker can use both.

The xid of HELLO and ACCEPT must be the same and must match the discovery operation. A session started by the Host without
discovery uses a non-zero xid generated by the Host.

Each direction is closed with DATA_END_STREAM. The session is complete when both sides have ended; when flags asked for
KEEP_CONNECTED the link returns to CONNECTED_IDLE, otherwise it may disconnect. RESET ends both sides immediately.

STATUS payload:

| Field | Size | Description |
|---|---:|---|
| code | 1 | Only 0x00 IN_PROGRESS is defined for now |
| detail | remaining | Specific to the profile, may be empty |

The first byte of the RESET payload is the reason:

| Value | Name | Worth a retry with another Host? |
|---:|---|---|
| 0x10 | NO_NETWORK | Yes |
| 0x11 | UPSTREAM_FAILED | Depends on the policy above |
| 0x12 | UPSTREAM_TIMEOUT | Yes |
| 0x13 | REJECTED | No |
| 0x14 | UNSUPPORTED_PROFILE | No |
| 0x15 | PROTOCOL_ERROR | No |
| 0x16 | BUSY | Yes, after a back-off |
| 0x17 | SECURITY_ERROR | No |
| 0x18 | LIMIT_EXCEEDED | No |
| 0x19 | UNSUPPORTED_OPCODE | No |

The core never retries on its own. It reports the result, and product policy decides about attempt, back-off, another Host or Wi-Fi
instead.

---

## 9. HTTP profile

The HTTP profile is a bounded request-response. The ESP32 is usually the initiator; the Host sends the request upstream.

The first logical message of the request:

~~~text
method       1 byte
url_len      2 bytes
headers_len  2 bytes
url          url_len bytes, UTF-8, no NUL
headers      headers_len bytes, UTF-8
body         remaining stream bytes
~~~

method:

| Value | Method |
|---:|---|
| 0x01 | GET |
| 0x02 | POST |
| 0x03 | PUT |
| 0x04 | PATCH |
| 0x05 | DELETE |
| 0x06 | HEAD |
| 0x07 | OPTIONS |

headers use the standard text form, Name: value followed by CRLF; no empty CRLF line is required after the last header. A header
name or value must not contain CR, LF or NUL. The reference core refuses an empty line in headers, also after the last one, and a url with a control byte
(0x00 to 0x1f, 0x7f) as malformed.

Host response:

~~~text
status       2 bytes
headers_len  2 bytes
headers      headers_len bytes, UTF-8
body         remaining stream bytes
~~~

The reference core refuses a status outside 100 to 599 as malformed.

The length of the body is not part of the profile header; DATA_END_STREAM is the only end marker. An HTTP 4xx or 5xx is a valid
response, not UPSTREAM_FAILED. UPSTREAM_FAILED only means that no valid HTTP response could be obtained.

Both http and https URLs are executed by the Host. The TLS of https ends at the Host, so the Host can see the content. When
end-to-end TLS is needed, use the Opaque stream and let the real endpoints handle the TLS bytes.

url_len, headers_len and the accumulated size of the body must first be compared with the limits the caller has set. Going over a
limit is answered with RESET: LIMIT_EXCEEDED.

### 9.1 Golden vectors

Integers are big-endian, as everywhere in this protocol (§4). The bytes below are the test constants of `tests/host/test_http.c` and what `profiles/http.c` was
written against; they are examples only and do not change the definitions above.

The head of the first logical message of a request (GET, url `http://example.com/a`, headers `Accept: */*`; the body is empty, and
body bytes would follow the headers directly):

~~~text
01                                          method GET
00 14                                       url_len 20
00 0b                                       headers_len 11
68 74 74 70 3a 2f 2f 65 78 61 6d 70 6c 65
2e 63 6f 6d 2f 61                           "http://example.com/a"
41 63 63 65 70 74 3a 20 2a 2f 2a            "Accept: */*"
~~~

The head of a response (status 200, headers `Content-Type: text/plain`):

~~~text
00 c8                                       status 200
00 18                                       headers_len 24
43 6f 6e 74 65 6e 74 2d 54 79 70 65 3a 20
74 65 78 74 2f 70 6c 61 69 6e               "Content-Type: text/plain"
~~~

### 9.2 Golden vectors: a body, a refusal, a whole exchange

Same rules as 9.1: examples of the definitions above, taken from `tests/host/test_http.c` and `tests/host/test_http_client.c`.

A POST with a body. The head is the request head of 9.1 with method 02, url `http://example.com/a`, headers
`Content-Type: text/plain` (24 bytes, `00 18`), and the two body bytes `hi` follow the headers directly:

~~~text
02 00 14 00 18
68 74 74 70 3a 2f 2f 65 78 61 6d 70 6c 65 2e 63 6f 6d 2f 61    url
43 6f 6e 74 65 6e 74 2d 54 79 70 65 3a 20 74 65 78 74 2f 70 6c 61 69 6e    headers
68 69                                                          body "hi"
~~~

A 404 is a response, not a failure (status 404, headers `Content-Length: 2`, body `no`):

~~~text
01 94 00 11
43 6f 6e 74 65 6e 74 2d 4c 65 6e 67 74 68 3a 20 32            headers
6e 6f                                                          body "no"
~~~

A whole GET over a GATT link, as the four frames that cross it (frame = seq 2 bytes, opcode 1 byte, payload; both sides
announce `max_rx_payload` 0x0200; xid 0x1234; the initiator's node_id is 0x0102030405060708 and the responder's is
0x1112131415161718). The request is the 9.1 request head, the response is the 9.1 response head followed by the body `ok`:

~~~text
Control   initiator -> responder   00 00 10  01 01 00 1234 0102030405060708 0200      HELLO, profile 01 (HTTP)
Control   responder -> initiator   00 00 11  01 00 1234 1112131415161718 0200         ACCEPT
Reliable  initiator -> responder   00 01 03  <request head of 9.1>                    DATA_END_MESSAGE_STREAM
Reliable  responder -> initiator   00 01 03  00 c8 00 18 <headers of 9.1> 6f 6b       DATA_END_MESSAGE_STREAM
~~~

Both directions are closed by their last frame (opcode 03 is DATA_END_MESSAGE plus DATA_END_STREAM), so the session is
complete when the response has arrived: no extra frame, no RESET. A request or response may of course be cut into more DATA
frames; the receiver streams the head and the body (`bl_http_rx` in `include/borrowlink/http.h`) whatever the cut.

---

## 10. Opaque stream profile

The Opaque stream is a long-lived full-duplex channel for bytes or messages. It is meant for a WebSocket proxy, a TCP tunnel or any
other protocol the core does not interpret.

- DATA_END_MESSAGE keeps the message boundary of WebSocket or of the application.
- DATA_END_STREAM closes only the sending direction.
- The two directions may be interleaved.
- The core does not interpret the payload of the stream.
- Keepalive, WebSocket ping/pong and reconnecting upstream belong to the profile adapter of the Host.

The v1 core only guarantees framing and life cycle; the target, authentication and metadata of the upstream protocol are defined by
the concrete stream profile. A Host that does not implement that profile must send RESET: UNSUPPORTED_PROFILE.

---

## 11. Message broker profile

The Message profile offers "register whom to listen to" and small publish/deliver messages. Each broker command is one logical
message that ends with DATA_END_MESSAGE. Multi-byte fields are big-endian.

v1 supports only an exact source_node_id + topic; there are no wildcards.

### 11.1 Commands

SUBSCRIBE, command 0x01:

~~~text
command          1 byte
request_id       2 bytes
source_node_id   8 bytes
topic            2 bytes
lease_seconds    2 bytes
queue_policy     1 byte
~~~

UNSUBSCRIBE, command 0x02:

~~~text
command          1 byte
request_id       2 bytes
source_node_id   8 bytes
topic            2 bytes
~~~

PUBLISH, command 0x03:

~~~text
command          1 byte
message_id       2 bytes
topic            2 bytes
payload          remaining message bytes
~~~

DELIVER, command 0x04:

~~~text
command          1 byte
message_id       2 bytes
source_node_id   8 bytes
topic            2 bytes
payload          remaining message bytes
~~~

ACK, command 0x05:

~~~text
command          1 byte
request_id       2 bytes
status           1 byte
~~~

queue_policy:

| Value | Policy |
|---:|---|
| 0x00 | ONLINE_ONLY, keep no messages while offline |
| 0x01 | LATEST, keep only the newest message of each source/topic |
| 0x02 | FIFO_BOUNDED, keep messages up to a bounded capacity set by the Host |

ACK status:

| Value | Status |
|---:|---|
| 0x00 | ACCEPTED |
| 0x01 | REJECTED |
| 0x02 | NO_CAPACITY |
| 0x03 | UNKNOWN_SOURCE |
| 0x04 | NOT_AUTHORIZED |

When lease_seconds is 0 the subscription ends with the link; otherwise it is kept for at most that many seconds. The subscriber is
the source of truth of its subscriptions and must register again after a reconnect or a change of Host. Subscriptions and mailboxes
of different Hosts are not synchronised automatically.

The Host must fill DELIVER.source_node_id with the node_id verified through HELLO and must not trust a source that the publisher's
payload claims. A RELIABLE message requires an ACK; a REALTIME PUBLISH/DELIVER may be lost or skip numbers and is not sent again.

The capacity of a Host's queue is an explicit limit. When it is full the Host answers NO_CAPACITY; it must not grow without bound or
silently drop a RELIABLE message.

A request_id must not be reused by the same endpoint before its ACK has arrived. The publisher increments message_id within each
topic, modulo 65536. (The reference core uses one counter for all its topics and for request_id, and skips 0, so a gap in the
message_id of one topic does not show that a message was lost.) The request_id of an ACK to a PUBLISH or a DELIVER is the
message_id of that message. ACCEPTED from the broker for a PUBLISH only means that the message was accepted or put into the local mailbox;
it does not mean that a subscriber received it, and does not guarantee that it survives a crash of the Host.

A REALTIME PUBLISH and DELIVER must each fit into a single DATA_END_MESSAGE frame; above the negotiated maximum payload the layer
above makes it smaller or uses RELIABLE. This way the loss of one frame cannot break the boundaries of later messages.

---

## 12. What advertising, subscriptions and real-time delivery guarantee

BorrowLink's guarantee depends on the state of the receiver:

| State | Guarantee |
|---|---|
| CONNECTED_IDLE / ACTIVE | The Host can try to forward immediately |
| DISCONNECTED with a valid subscription lease | Kept according to queue_policy, delivered after a reconnect |
| Beacon policy DISABLED and no connection | The Host has no way to wake the device |
| REALTIME delivery | Best effort, loss is allowed |

Advertising only says "something may be worth handling"; it does not say that a message was delivered. Reliable delivery must go
through the encrypted link, a session, and an ACK or the completion of the stream.

Background scanning and execution on a phone are limited by the scheduling of its OS, so a fixed discovery latency cannot be
promised. CONNECTED_IDLE can lower the cost of reconnecting, but the Host may still end the connection or refuse the low-power
parameters that were asked for.

---

## 13. The mesh boundary

v1 is a single-hop protocol and has no ttl, route_id or relay role. That is on purpose:

- The Host's broker already does source/topic subscriptions.
- Large HTTP/WebSocket payloads do not suit flooding.
- A mesh of our own would repeat routing, replay protection, provisioning and key management.

A mesh is added only when three conditions hold together: there is no Host, the direct radio range must be exceeded, and a relay with
permanent power is on site.

A future mesh should be a transport adapter, for example a custom model of ESP-BLE-MESH. The payload of a BorrowLink session can be
mapped to native mesh messages, but routing, TTL, relay, Friend, Low Power Node and network security are the native mesh stack's job
and do not enter the protocol core.

---

## 14. The boundary between core and adapter

The target structure of the repository:

~~~text
include/borrowlink/
  borrowlink.h

src/
  wire.c
  session.c

profiles/
  http.c
  message.c

adapters/esp_idf/
  gatt.c
  storage.c

tests/
  host/
  fake_adapter/
~~~

The pure C core:

- is C11;
- allocates no heap memory;
- creates no threads;
- does no I/O;
- does not read the system clock or a random source;
- includes no ESP-IDF, FreeRTOS, socket, HTTP or BLE header;
- gets state, buffers, time, random numbers and limits from the caller.

The state machine is a deterministic reducer:

~~~c
bl_result bl_session_step(
    bl_session *state,
    const bl_event *event,
    bl_action *action);
~~~

One event produces at most one action. After executing the action the adapter reports back with a success or failure event. A byte
view inside an action is only guaranteed to be valid until the next step; a caller that needs the data longer must copy it.

Error classes of the core:

~~~text
CALLER_ERROR
PROTOCOL_ERROR
SECURITY_ERROR
LIMIT_EXCEEDED
TIMEOUT
TRANSPORT_ERROR
~~~

The core uses no errno, no log callback and no dynamic error strings.

The ESP-IDF adapter handles:

- the GAP/GATT life cycle;
- bonding and encrypted permissions;
- the monotonic clock and random numbers;
- node_id, bonds and the beacon policy in NVS;
- connection parameters and power calibration;
- turning BLE callbacks into core events and executing the actions of the core.

Host implementations can reuse the wire and session core, but the Host broker, the background life cycle of the OS, the HTTP client
and the WebSocket client stay in each Host project.

---

## 15. Verification and open measurements

### 15.1 Required host-side checks

- The public headers compile as C11 and C++17.
- Golden vectors for discovery, frames, HTTP and messages.
- Truncated input, reserved opcodes, wrong lengths, integer overflow.
- RELIABLE sequence mismatch and REALTIME gap/wrap.
- Legal and illegal state transitions of the reducer.
- The limits of caller-owned buffers and zero-length payloads.
- A complete advertise → connect → session → idle/off trace with the fake adapter.

The parser and the reducer must run under ASan/UBSan. Fuzz targets are added once the parser API is stable; they are not a
precondition of the first skeleton.

### 15.2 Values that must not be fixed before running on a board

- The short and the extended discovery window.
- The presence/announcement interval and the number of repeats.
- The CONNECTED_IDLE interval, peripheral latency and supervision timeout.
- The ACTIVE connection interval.
- The MTU and connection parameters each Host accepts.
- Throughput, packet loss and power use of RELIABLE and REALTIME.
- The SoC's limits for connecting and advertising at the same time.
- The mailbox capacity and queue policy of a product.
- The time and energy of a Wi-Fi scan of a single channel.

Every board may have different calibration values, but must not change the wire format or the meaning of the states in this document.

---

## 16. Order of implementation

1. The wire codec and golden vectors.
2. The reducer for a single session, RELIABLE first.
3. The fake adapter and host sanitizers.
4. The ESP-IDF GATT adapter, bonding and the discovery beacon.
5. The HTTP profile.
6. Power measurement and calibration of CONNECTED_IDLE.
7. The Message subscription/profile.
8. REALTIME delivery.
9. An Opaque stream or a native mesh adapter, only when a real product needs one.

Every step must keep the boundary of the core: no heap, no I/O, caller-owned memory.
