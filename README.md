# noqeri-net

A Noqeri net library for Noqeri edition 2026. The source stays portable; host-dependent operations are exposed only through explicit, validated extern boundaries.

## Layout

- `package.noqeri`: canonical package manifest.
- `src/net.noqeri`: exported library source.
- `tests/release_smoke.noqeri`: deterministic source-level smoke fixture.
- `API_REFERENCE.md`: public API and host-boundary notes.

Run the smoke fixture with the Noqeri compiler available in the SDK:

```sh
noqeri check src/net.noqeri
noqeri test tests
```

The canonical distribution archive is a deterministic `.ndl` tar.gz containing this manifest, source, docs, and tests.

## Transport contract

`NetSocketBuffer` is an in-memory frame queue, not a real network connection. Its TLS field is metadata only; it does not negotiate or encrypt TLS. Frame lengths are limited to 65,535 bytes, a too-small receive buffer leaves the frame queued, and an empty frame is valid. Callers must provide real transport, timeout and authentication separately.
