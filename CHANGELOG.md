# Changelog

## [Unreleased]

- Enumerate linked namespace bindings in image order. Rebuild JavaScript images with the matching compiler to encode UTF-16 export order.

- Extracted the portable ZX01 loader, interpreter and host interfaces with their Git history. Added a standalone headless archive build and fixture comparison against pinned zx-spec sources.
- Remove the Lua bxor fast path and require exact loader parity with the corrected ZX01 guarded selector fixtures.
