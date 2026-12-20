# Relative to the source root in both the standalone tree and SDK mounts.
# Ports supply context switching, registry, device I/O and display services.
ZX_PORTABLE := src/zx/launch.c src/zx/execute.c src/zx/value.c src/zx/native.c
ZX_PORTABLE += src/zx/table.c src/zx/lua.c src/zx/protect.c src/zx/frontend.c
ZX_PORTABLE += src/zx/number.c src/zx/load.c src/zx/json.c src/zx/resources.c
ZX_PORTABLE += src/zx/async.c src/zx/fiber.c src/pcre2.c
