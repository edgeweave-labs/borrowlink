# Security policy

## Reporting a vulnerability

Please do not open a public issue for a security problem. On GitHub use **Security > Report a vulnerability** of this repository, or open an
issue that only asks for a private channel. Say what you found, how to reproduce it, which commit you used and the impact you expect.

## What BorrowLink protects, and what it does not

- BorrowLink itself does not encrypt. Over Bluetooth LE it relies on bonding and encrypted characteristics (section 5 of the
  [specification](docs/PROTOCOL.md)), which the adapter must set up.
- The stream binding over TCP has neither encryption nor authentication. Outside one machine it needs TLS or equivalent protection.
- A gateway that carries HTTPS for a device can read the URL, headers, body and tokens. There is no end-to-end encryption in the HTTP profile.
- Advertising is not authenticated. It may trigger a connection, never an action that needs permission.

## Supported versions

Fixes go to the main branch. The protocol is a draft and there is no version with long-term support.
