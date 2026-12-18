# ENet (vendored)

`enet.h` is the single-header ENet fork by zpl-c, exactly as published. It is
not patched, and should stay that way: everything FH needs on top of it is in
`src/net/transport.c`, the only file that includes it.

| | |
|---|---|
| Source | https://github.com/zpl-c/enet |
| Tag | v2.7.3 (1 December 2026) |
| Commit | 0f2cd89ece8d2c626d5aaef3a748ea888de388d8 |
| File | `include/enet.h`, also the release asset `enet.h` |
| SHA-256 of `enet.h` | 9e9ce53e0d43e35cd6ba8fd1593613fc270476a24fc95a25d754c9e9d10f00eb |
| SHA-256 of `LICENSE` | 4c5dff39c69962fbfeb9f7345eeade875107932e640b26bf1009315c86298e89 |
| Licence | MIT, see `LICENSE` |

To upgrade: replace both files from a tag, update this table, then

1. rebuild and compare `nm -g src/net/transport.o` with `src/net/enet_names.h`.
   Every external `enet_*` function must be listed there, so that a program
   embedding FH can link its own copy of ENet (`tests/net/check_symbols.sh`);
2. read what `transport.c` says about the ENet internals it relies on;
3. run the `test_net_*` tests, also with `make TARGETS=asan`.
