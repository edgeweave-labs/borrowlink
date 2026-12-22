# BorrowLink

BorrowLink lets a small device hand work to a trusted gateway nearby, use that gateway's network connection, and disconnect when the
transaction is complete. A battery-powered ESP32 can fetch a page or exchange messages over Bluetooth LE or a local socket without
joining a Wi-Fi network itself.

This repository holds the protocol specification and a portable C11 core: no heap, no I/O, no clock, no platform headers. It builds on a
PC and as an ESP-IDF component.

- [Protocol specification](docs/PROTOCOL.md) ([繁體中文](docs/PROTOCOL.zh-TW.md))
- [Writing an adapter](docs/adapter-guide.md): connecting the core to a real transport
- [Open questions for draft-3](docs/draft-3-proposal.md)

## Status

The protocol is **draft-2**. The wire format may still change, so pin a commit or a tag.

| Part | State |
|---|---|
| Byte codec: beacon, frames, HELLO, ACCEPT | Implemented |
| Session: initiator role, RELIABLE delivery, close, RESET | Implemented |
| Message profile (publish, subscribe, deliver) | Implemented |
| HTTP profile: request and response heads, limits, streaming receive | Implemented |
| Stream binding (over TCP) | Implemented; a proposal for draft-3, not in the specification yet |
| Responder role, REALTIME delivery | Not implemented; `bl_session_init()` refuses them with an explicit error |
| Opaque stream profile | Not implemented |
| BLE GATT adapter, bonding | Not in this repository |

BorrowLink is the transport of [EdgeWeave](https://github.com/edgeweave-labs/edgeweave), whose Hub is the gateway side.

## Quick start on a PC

You need a C11 and a C++17 compiler, `make`, and the ASan and UBSan libraries. On Debian or Ubuntu that is
`sudo apt install build-essential git`.

```sh
git clone https://github.com/edgeweave-labs/borrowlink.git
cd borrowlink
tests/host/run.sh
```

The script builds the core as C11 and the headers as C++17, runs the unit tests, checks that the core imports nothing but memory
functions, and runs the tests again under the sanitizers. The last line is `OK`. Without the sanitizer libraries, set
`BL_SKIP_SANITIZERS=1`.

A first program, which encodes the 6 bytes a device puts into its advertising:

```c
#include <stdio.h>
#include <borrowlink/borrowlink.h>

int main(void)
{
    bl_beacon beacon = {
        .version = BORROWLINK_PROTOCOL_VERSION,
        .profile = BORROWLINK_PROFILE_HTTP,
        .xid = 0x1234,
    };
    uint8_t bytes[BORROWLINK_BEACON_SIZE];

    if (bl_beacon_encode(bytes, sizeof bytes, &beacon) != BL_OK) {
        return 1;
    }
    for (size_t i = 0; i < sizeof bytes; ++i) {
        printf("%02x ", bytes[i]);
    }
    printf("\n");
    return 0;
}
```

Save it as `hello.c` in the repository, then:

```sh
cc -std=c11 -Iinclude hello.c src/wire.c -o hello && ./hello    # prints: 01 01 12 34 00 00
```

`make -C examples/linux-node` builds a complete node that talks to an EdgeWeave Hub over TCP.

## Use it in an ESP-IDF project

BorrowLink is an ESP-IDF component without dependencies. It is built and tested with ESP-IDF v5.5.2; CI builds it for the ESP32-S3. The
core contains nothing specific to a chip.

Add it to `main/idf_component.yml`:

```yaml
dependencies:
  borrowlink:
    git: https://github.com/edgeweave-labs/borrowlink.git
    version: v0.1.0
```

The tag `v0.1.0` contains only the byte codec. For the session, the profiles and the stream binding, use the full hash of a later commit as
`version`. The version of the component is separate from the version byte of the wire protocol, which is `0x01`.

To build the example project, with ESP-IDF v5.5.2 activated in the shell:

```sh
idf.py -C examples/component-smoke set-target esp32s3 build
```

The checkout must be in a folder named `borrowlink`: ESP-IDF names a component after its folder. `scripts/bootstrap-idf.sh` installs that ESP-IDF version into `../.tools/` next to this checkout when you do not have it.

## Layout

| Path | Content |
|---|---|
| `include/borrowlink/`, `src/` | The core: `borrowlink.h` (codec), `session.h` (session reducer), `binding.h` (stream binding) |
| `profiles/` | Message and HTTP profiles |
| `adapters/common/` | Platform-neutral driver, and an HTTP client on top of it |
| `examples/linux-node/` | Reference node with a POSIX socket adapter |
| `examples/component-smoke/` | ESP-IDF project that compiles the component |
| `tests/host/`, `tests/fake_adapter/` | Unit tests and an in-memory transport |
| `tests/interop/` | Runs the C node against EdgeWeave's Python Hub; needs an EdgeWeave checkout |

## Contributing and security

See [CONTRIBUTING.md](CONTRIBUTING.md) and [SECURITY.md](SECURITY.md).

## License

Apache-2.0, see [LICENSE](LICENSE). The repository contains no third-party code.
