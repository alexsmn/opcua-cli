# opcua-cli

Talk to an OPC UA server from your terminal. One binary, no interpreter or
packages to install, and `--json` output you can pipe into `jq`.

```console
$ opcua-cli browse opc.tcp://localhost:4840 /Objects --recursive --depth=2
$ opcua-cli read   opc.tcp://localhost:4840 "ns=2;i=41"
$ opcua-cli watch  opc.tcp://localhost:4840 "ns=2;i=41" --interval=250 --json
$ opcua-cli events opc.tcp://localhost:4840 --count=5
```

## Install

```sh
# Linux x64
curl -LO https://github.com/alexsmn/opcua-cli/releases/latest/download/opcua-cli-linux-x64.tar.gz
tar xzf opcua-cli-linux-x64.tar.gz
./opcua-cli-linux-x64/bin/opcua-cli --help
```

The macOS archive (Apple silicon) is on the
[releases page](https://github.com/alexsmn/opcua-cli/releases/latest). Every
archive has a SHA-256 checksum beside it. On Windows, build from source for now.

**`events`, `subscribe` and `dump:nodeset` are newer than release v0.1.0.** Build
from source to use them. The v0.1.0 binary accepts `dump:nodeset`, but writes an
empty file. This README describes the current source, and other commands have
gained options and clearer errors since v0.1.0 too.

## What it does

| Command | Use it to |
|---|---|
| `browse` | List nodes, one level or the whole tree |
| `read` | Read a node's value or another attribute |
| `write` | Write a node's value |
| `watch` | Poll a value and print a line per sample |
| `subscribe` | Put many nodes on one subscription and count what arrives |
| `events` | Stream events from a node |
| `endpoints` | See which endpoints a server offers |
| `dump:nodeset` | Save a server's address space as NodeSet2 XML |
| `generate:nodeset` | Generate C++ node constants from a NodeSet2 file |

A rejected `write` or `browse` exits with a non-zero code, so a script can tell.
`read` prints the server's status and exits with 0 even when the status is Bad:
check the `Status` field. Errors that are easy to misread come with a hint.

Every command and option is in [docs/commands.md](docs/commands.md), and the
output format in [docs/output.md](docs/output.md).

## Current limits

- `opc.tcp://` only. WebSocket and HTTPS endpoints are refused with an
  explanation; see [docs/transport.md](docs/transport.md).
- Unsecured endpoints only. The options for a certificate, a key and a security
  policy are accepted but have no effect yet.
- NodeIds are written as `i=N`, `ns=N;i=N` or `ns=N;s=TEXT`. GUID and
  ByteString identifiers are not supported.

## Build

You need CMake 3.28, a C++23 compiler and
[vcpkg](https://github.com/microsoft/vcpkg), which builds the dependencies.

```sh
cmake -S . -B build/release -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build build/release
```

With vcpkg checked out beside this repository, as `../vcpkg`, there are presets
for a debug build. On macOS with Apple silicon:

```sh
cmake --preset vcpkg
cmake --build --preset vcpkg
```

On Windows with Visual Studio 2022:

```sh
cmake --preset vcpkg-windows
cmake --build --preset vcpkg-windows
```

Pushing a version tag makes GitHub Actions build the archives for Linux x64,
macOS arm64 and Windows x64 and publish them as a release.

## Credits

The command set follows
[php-opcua/opcua-cli](https://www.php-opcua.com/documentation/opcua-cli/v4.4.x).
Built on [open62541pp](https://github.com/open62541pp/open62541pp).

## License

MIT. See [LICENSE](LICENSE).
