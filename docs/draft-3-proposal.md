# Proposed changes for BorrowLink draft-3

Status: proposal, **not yet merged into PROTOCOL.md**. The protocol is decided by its owner; this document only lists the points that
were unclear while the session, the Message profile and the stream binding were implemented, with suggested wording. For each point it
says what the C side (this repository) and the Python side of EdgeWeave (`link/` of the EdgeWeave SDK, `hub/` of the platform) do
today. Neither side was changed to suit the other: both follow the text of draft-2 and chose for themselves only where the text says
nothing.

Date: 2026-11-15. Implementation: `src/session.c`, `profiles/message.c`, `src/binding.c`. Python: `link/session.py`,
`link/message.py`, `hub/hub.py` of EdgeWeave (the output of `tests/interop/run.sh` names the version that was really tested).

## 1. Stream binding (a new section)

GATT stays the native carrier. Devices on Wi-Fi and nodes that are programs on a host use the same session and
profiles over another carrier. Implementation: `include/borrowlink/binding.h`, `src/binding.c`.

### 1.1 Record format

On a byte stream every frame is preceded by 3 bytes (big-endian):

| Offset | Field | Size | Description |
|---:|---|---:|---|
| 0 | channel | 1 | 0 Control, 1 Reliable Data, 2 Realtime Data (the three characteristics of §6) |
| 1 | length | 2 | Length of the frame that follows, including its 3-byte header |
| 3 | frame | length | The frame of §7, unchanged |

- Channel and opcode belong together as in §7: Control accepts only HELLO/ACCEPT/STATUS/RESET, Reliable/Realtime only the DATA family.
- length has only 16 bits: a frame is at most 65535 bytes, so `max_rx_payload` is at most **65532** on this carrier.
- The receiver checks as soon as it has read the 3-byte record header, without waiting for the body:
  - length larger than its own `max_rx_payload + 3` → `RESET: LIMIT_EXCEEDED`
  - length < 3 or channel > 2 → `RESET: PROTOCOL_ERROR`
  - channel and opcode do not match, or a Realtime channel in a RELIABLE session → `RESET: PROTOCOL_ERROR`
  - the length limit is checked first and the channel second (the same order in both implementations, so both give the same reason for
    the same bad data).
- HELLO and ACCEPT each take seq 0 of their direction; counting goes on from 1 (see §3, item 9).

### 1.2 Abilities and limits

- RELIABLE only (TCP is already reliable and ordered). When HELLO asks for REALTIME the Host downgrades to RELIABLE (§8 allows it).
- No bonding. Authentication is the job of a layer above the carrier (EdgeWeave currently uses a token provisioned in advance, in the
  first message after the session opens; that is an application rule of EdgeWeave, not of BorrowLink). A Wi-Fi carrier that leaves the
  machine needs TLS or equivalent protection.
- `max_rx_payload` has no ATT_MTU to follow; each side announces its own. **Suggested minimum: 14.** The payload of ACCEPT is 14 bytes
  and the initiator uses its own `max_rx_payload + 3` as the limit of a record, so below 14 it could not receive the ACCEPT. The C side's
  `bl_session_init()` refuses values below 14.

### 1.3 Ending (suggested for §8)

§8 says that each direction is closed with DATA_END_STREAM and that the session is complete when both have ended, but not what happens
when the transport closes first. A byte stream has no "the link is simply gone" as GATT has, so a rule is needed:

> On a byte-stream carrier, an orderly close of the transport by the peer (TCP FIN) counts as the end of the peer's direction.
> If this side has already sent DATA_END_STREAM and no message of the peer is open, the session completes normally; otherwise that
> is a transport error. A message is open from its first byte until DATA_END_MESSAGE or DATA_END_STREAM.
> A close inside a record is a transport error in any case: the peer was still sending something.
> An abnormal end of the transport (RST, timeout) is always a transport error.

The C side expresses the rule with two separate events, `BL_EV_LINK_CLOSED` (orderly close) and `BL_EV_LINK_LOST` (error). The reasons are
in §3, items 11 and 12.

## 2. Reserved topics and point-to-point messages

### 2.1 Reserved range

Suggested split of the 16-bit topic of the Message profile:

| Range | Use |
|---|---|
| 0x0000 | Reserved (not used) |
| 0x0001–0x00FF | Fixed uses of the layer above the Host's broker; an implementation of a profile must not use them for ordinary data points |
| 0x0100–0xFFFF | Assigned by each device in its capability manifest |

What EdgeWeave uses today (`[topics]` in `contract/capabilities.toml` of its SDK; BorrowLink does not interpret them):

| topic | Use | Direction |
|---:|---|---|
| 0x0001 | Capability manifest (the first message after a node connects; may be published again as an update) | node → Host |
| 0x0002 | RPC request | caller → Host → target node (the Host sends DELIVER to the target; source_node_id is the verified caller) |
| 0x0003 | RPC reply | target node → Host → caller |
| 0x0004 | Changes of the directory (LATEST: a new subscriber gets the whole directory at once) | published by the Host |

The BorrowLink core does not know these topics; they are application rules above the Message profile. That is why `message.h` has no
topic constants.

### 2.2 Point-to-point DELIVER (needs a formal definition)

The subscription of §11 has only an exact `source_node_id + topic` and no wildcard. When the Host wants to hand a node the request
"someone calls you", the node cannot know the caller in advance and cannot SUBSCRIBE. What EdgeWeave does: for reserved topics the Host
sends DELIVER directly, **without a matching SUBSCRIBE**.

Suggested addition to §11: "A DELIVER in the range 0x0001–0x00FF needs no earlier SUBSCRIBE; the receiver handles it by the topic and the
verified `source_node_id`." The Message profile of the C side never compares a DELIVER with subscriptions (it has no table of them), so it
receives these; if the core gets such a table one day, this rule must be settled first.

## 3. Ambiguities and suggested wording

"C" is what this repository does, "Py" is what the Python side of EdgeWeave does.

| # | Place | What is unclear | C | Py | Suggestion |
|--:|---|---|---|---|---|
| 1 | §8 HELLO | HELLO/ACCEPT have no flags and `KEEP_CONNECTED` exists only in the beacon; a carrier without a beacon (stream binding, started by the Host) cannot say whether to stay connected after the session | `bl_session_config.keep_connected` comes from the caller (from the beacon or a product setting) | Not handled (TCP has no such notion) | Add 1 byte of flags to HELLO (`KEEP_CONNECTED`, reserved bits), or say plainly that only a beacon can carry it and product policy decides elsewhere |
| 2 | §11 | How the Host hands a request to a node that is not a subscriber is not defined | Does not compare subscriptions, simply receives | The Host sends DELIVER directly | See 2.2 |
| 3 | §11 ACK | ACK has only `request_id`, PUBLISH and DELIVER only `message_id`; which field an ACK of a PUBLISH/DELIVER uses is not written | As Py: `request_id` of the ACK carries the `message_id` of the message it confirms | Same | Write: "when an ACK confirms a PUBLISH/DELIVER its request_id field carries that message_id" |
| 4 | §11 | `message_id` is "incremented by the publisher within each topic", but an ACK is matched by one id, so separate counters collide with `request_id` and with each other | `bl_msg_client`: one counter for request_id and message_id, skipping 0 and ids that still wait for an ACK; a full pending list gives `BL_ERROR_LIMIT_EXCEEDED` | One counter, never 0 | "request_id and message_id of one endpoint share one 16-bit increasing space; no reuse before the ACK arrives; 0 is not used" (easier than counting per topic, and it cannot collide). If counting per topic is to stay, ACK needs a topic field |
| 5 | §11 | Is the `message_id` of a DELIVER the publisher's, or numbered again by the Host? | Does not care; only uses it for the ACK | Keeps the publisher's | "The Host numbers again for each subscriber" (otherwise the ids of two publishers collide). Must be decided before the meaning of ACK can be fixed |
| 6 | §7, §8 | Which reason a RESET gives for a seq that is not consecutive | `PROTOCOL_ERROR` | `PROTOCOL_ERROR` | Write it into §7 |
| 7 | §15.1 | Asks for golden vectors of messages, but the document has none | See §4: one for each of the five commands, identical bytes on both sides | Same | Merge into PROTOCOL.md |
| 8 | §11 | With a non-zero lease, is the subscription kept when the same node opens a new session or the Host restarts? | The broker belongs to the Host; not implemented in C | Keeps the mailbox and delivers after a reconnect; not kept over a restart of the Host | Say it |
| 9 | §7 | "seq starts at 0": do HELLO and ACCEPT each take seq 0 of their direction, with DATA from 1? Not stated | Yes (HELLO seq 0, ACCEPT seq 0, then from 1); RESET/STATUS take a seq too | Same | Write it into §7 |
| 10 | §8 | HELLO at the same time: "the Host cancels its own HELLO", but that HELLO has used seq 0; is the seq of the following ACCEPT 0 or 1? | In HELLO_SENT a HELLO of the Host is ignored and uses no seq (ACCEPT is expected with seq 0); the responding side of Py never meets this (the Hub does not start a HELLO) | — | "A cancelled HELLO does not count in seq; the next frame of the Host (ACCEPT) still has seq 0", or forbid the Host to send HELLO outside idle |
| 11 | §7, §8 | Is it an error when DATA_END_STREAM arrives while a logical message is still open (no END_MESSAGE)? | An error: the reducer sets `msg_truncated` in DELIVER_DATA and the driver of the Message profile answers `RESET: PROTOCOL_ERROR` | **Silently drops the half message** and treats the connection as closed normally (measured: the `hub` trace has only `link_down: closed`, no protocol_error) | "An error for the Message profile; for the Opaque stream the profile decides", with the RESET reason |
| 12 | §8 | Half close: after the peer's DATA_END_STREAM, may this side go on sending, and who closes the connection before both have ended? | It may (until its own END_STREAM); DATA after the peer's END_STREAM is `PROTOCOL_ERROR` | On a node's DATA_END_STREAM the Hub **closes the whole TCP connection without sending its own DATA_END_STREAM** (measured: the next thing the node reads after its END_STREAM is EOF) | Decide first whether half close is supported. If not: "DATA_END_STREAM of either side ends the session". If yes: the Hub must send its own END_STREAM. Until then the C side is compatible with both through the `LINK_CLOSED` rule of §1.3 |
| 13 | §7, §8 | The minimum of `max_rx_payload`, and whether it limits control frames | Limits only the payload of DATA; control frames are limited by the record length of the byte stream; initialisation requires ≥ 14 | Same (only DATA is checked); the record limit is `my_max_rx + 3` | State the minimum (≥ 14, so that ACCEPT fits) and "control frames are not bound by the payload limit of DATA", or count the sizes of HELLO/ACCEPT into the limit explicitly |
| 14 | §8 | A RESET without a reason byte (empty payload) | Treated as `PROTOCOL_ERROR` | Same | Say it |
| 15 | §8 STATUS | A STATUS without a code byte (empty payload), or with a code other than 0x00 | Empty payload → `RESET: PROTOCOL_ERROR`; an unknown code is handed up unchanged | Only stored | Say whether an unknown code is ignored or refused |
| 16 | §8 | Which reason to give when `selected_delivery` of ACCEPT is "higher" than HELLO asked for (an upgrade), or the xid does not match | `PROTOCOL_ERROR` | `PROTOCOL_ERROR` | Say it |
| 17 | §5.2 | The node_id in ACCEPT/HELLO does not match the bond: "must refuse", but with which RESET reason? | `bl_session_config.expected_peer_node_id` does not match → `SECURITY_ERROR` | (no bond on this carrier) | Name `SECURITY_ERROR` |
| 18 | §4 | Flags of a Presence beacon: §4 says the receiver ignores reserved bits, but `wire.c` returns `MALFORMED` for Presence as soon as a known flag is set, and lets unknown flags pass for other profiles | As in `wire.c` (existing behaviour, not changed) | Same | Explain why Presence is stricter, or make it uniform |
| 19 | §14 | It is not stated whether the link action at the end of `bl_session_step` waits for the adapter's confirmation | Every action must be answered with ACTION_DONE/ACTION_FAILED; `SET_LINK_IDLE`/`DISCONNECT` come after the last DONE | — | Write the concrete rule for "the adapter reports success or failure" into §14 (see the top of `session.h`) |
| 20 | §8 | No classification of the "cause" the core reports upwards when a session ends | `bl_reset_error_class()`: NO_NETWORK/UPSTREAM_FAILED/BUSY → TRANSPORT, UPSTREAM_TIMEOUT → TIMEOUT, SECURITY_ERROR → SECURITY, LIMIT_EXCEEDED → LIMIT, anything else → PROTOCOL | — | A table that maps the RESET reasons of §8 to the error classes of §14 |

## 4. Golden vectors suggested for PROTOCOL.md (identical bytes on both sides)

Message commands (field order of §11.1, big-endian):

```text
SUBSCRIBE    request_id 0x0001, source 0x0102030405060708, topic 0x0100, lease 60, LATEST
             01 0001 0102030405060708 0100 003c 01
UNSUBSCRIBE  request_id 0x0001, source 0x0102030405060708, topic 0x0100
             02 0001 0102030405060708 0100
PUBLISH      message_id 0x0002, topic 0x0100, payload dead
             03 0002 0100 dead
DELIVER      message_id 0x0003, source 0x1112131415161718, topic 0x0100, payload beef
             04 0003 1112131415161718 0100 beef
ACK          request_id 0x0002, ACCEPTED
             05 0002 00
```

A record of the stream binding (channel 1, length 5, frame `1234 01 aabb`):

```text
01 0005 123401aabb
```

`tests/host/test_message.c` and `tests/host/test_binding.c` contain these vectors. `tests/interop/test_crosscheck.py` also compares the C and
Python codecs of beacon, frame, HELLO, ACCEPT, Message commands and records byte by byte with random input, including invalid input.

## 5. No byte-format violation was found on the Python side

At the byte level (beacon, frame, HELLO, ACCEPT, the five Message commands, records of the stream binding) both sides agree; random tests
show no difference. The differences in behaviour are only items 11 and 12 of section 3 (the Hub's handling of END_STREAM differs from §8 of
PROTOCOL.md). Python was not changed for either, and C was not bent to suit it: C follows PROTOCOL.md (a message closed half-way is an error;
a session is complete only after END_STREAM from both sides) and adds one rule on a byte-stream carrier, "an orderly close of the transport
between two messages equals the peer's END_STREAM" (section 1.3), which should be written down.
