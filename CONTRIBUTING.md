# Contributing to BorrowLink

Bug reports, questions about the specification and pull requests are welcome.

## Before you open a pull request

- `tests/host/run.sh` must end with `OK`. CI runs it, and builds `examples/component-smoke` with the ESP-IDF version in `.idf-version`.
- A change of behaviour comes with a test. A change of the byte format comes with a golden vector.
- Write code comments, documents and commit messages in English.

## Rules

- **The specification comes first.** `docs/PROTOCOL.md` is the single source of truth for the wire format. Open an issue before you change it;
  unclear points go to `docs/draft-3-proposal.md`. When you change a table or constant, change `docs/PROTOCOL.zh-TW.md` as well.
- **The core stays pure.** `src/`, `profiles/` and `include/` use no heap, I/O, clock, random source, threads or platform headers
  (section 14 of the specification). `tests/host/check_core_purity.sh` enforces it. Platform code belongs in an adapter.
- **Invalid input is refused, never repaired.** A parser returns an error for truncated, reserved or oversized input.

By contributing you agree that your contribution is licensed under Apache-2.0.
