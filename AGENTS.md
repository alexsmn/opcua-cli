# AGENTS.md

Guidance for coding agents working in this repository.

## What this is

`opcua-cli` is a C++23 OPC UA **diagnostic client** — a command-line tool for
poking at a live OPC UA server: browse the address space, read and write
attributes, watch a value change, subscribe to a node's events, dump the
address space to a UANodeSet XML.

It is a port of the `php-opcua/opcua-cli` v4.4.x command surface (upstream docs:
https://www.php-opcua.com/documentation/opcua-cli/v4.4.x), built on
[`open62541pp`](https://github.com/open62541pp/open62541pp), the C++ wrapper
over `open62541`.

This is a **standalone repository**: the only thing it expects outside its own
directory is a vcpkg checkout.

## Layout

| Path | Contents |
|---|---|
| `src/cli.cpp` | Argument parsing, command dispatch, all human and `--json` output formatting. |
| `src/opcua_client.{h,cpp}` | The `open62541pp` client wrapper: connect, browse, read, write, endpoints, address-space crawl. All OPC UA value rendering lives here. |
| `src/nodeset.{h,cpp}` | UANodeSet XML reading (`generate:nodeset`) and writing (`dump:nodeset`). |
| `src/certificates.{h,cpp}` | Reads the client certificate, its key and the trusted certificates with OpenSSL. Kept apart from open62541. |
| `src/span_context.{h,cpp}` | Hand-rolled OPC UA Part 26 §5.6.4 `SpanContext` encoder for `read`'s trace-context flags. Deliberately dependency-free — see below. |

Everything but `cli.cpp` is the static library `opcua-cli-core`, so that the
tests in `tests/` can link it. Nothing else uses that library.

### The Part 26 encoder is meant to be hand-written

`src/span_context.cpp` encodes `SpanContextDataType` byte by byte from the
OPC UA Part 6 rules, and that is not an oversight to tidy up. open62541 ships no
Part 26 DataTypes, so there is nothing to call — but more importantly the point
of the code is to be an **independent** implementation. It exists so that a
server accepting the header proves something about the server rather than
about a library both ends share. Replacing it with a generated or borrowed
encoder would destroy exactly the property it was written for.

Two things it must keep doing:

- **Send meaningless values on request.** A null TraceId and a zero SpanId are
  the inputs a server's handling most needs testing on, so `--span-context`
  accepts them rather than validating them away.
- **Read the trace id as canonical Guid *text*, not raw bytes.** Part 3 §8.14
  and Part 6 §5.2.2.6 make a Guid four little-endian fields, so the two
  readings differ by a transposition of the leading eight bytes — and a server
  accepts either with a Good status. Part 26 v1.05.07 does not say which is
  intended. Changing the answer silently breaks correlation with every server
  that was tested against this one, so do not change it without being asked.

## Build

The default preset uses the **sibling vcpkg checkout at `../vcpkg`** in manifest
mode:

```sh
cmake --preset vcpkg
cmake --build --preset vcpkg
```

The binary lands at `build/vcpkg-make/opcua-cli`.

`cmake` is not on `PATH` in every shell on macOS here — it lives at
`/Applications/CMake.app/Contents/bin/cmake`. Prepend it rather than assuming
the bare name resolves, and never pipe a build through `tail`/`grep` without
checking the exit status: a pipeline reports the *last* command's status, so a
`command not found` on `cmake` silently looks like a successful build.

## Conventions

- Follow the surrounding style: Google-ish C++ (`.clang-format` is `BasedOnStyle: Chromium`),
  `PascalCase` functions, `snake_case` locals and struct members, two-space indent.
- Comments explain **why**, not what. The existing ones cite OPC UA part and
  section numbers where behaviour is spec-driven (e.g. status-code severity
  bits, Part 4 §7.38) — keep that up when touching protocol logic.
- Prefer fixing the tool over working around it in a caller. It is a diagnostic
  instrument; if it misreports what a server holds, that is the bug.

## Output contract

These are load-bearing, and scripts depend on them:

- **stdout carries only command output**, including `--json`. Client logs go to
  stderr and show warnings and errors only. Any one of `--debug`,
  `--debug-stderr` and `--debug-file=PATH` turns on full logging and picks
  where it goes (stdout, stderr, a file) — see the debug-flag entry below.
- `--json` must emit machine-usable types: array values are real JSON arrays
  with typed elements, not strings. Never reintroduce a placeholder like the
  old `"<array>"`.
- `watch` prints exactly **one line per sample** and flushes each tick, so it
  stays useful through a pipe. `events` does the same per event, and puts
  *everything* about the subscription itself — the confirmation line, the
  EventNotifier warning, rejected select clauses — on stderr, so stdout stays a
  clean stream of events.
- **Render what the server sent, defects included.** A field without a value
  renders `<null>` (JSON `null`), a zero-length ByteString `<empty>`, and an
  all-zero one as its true hex. Never blank or normalise any of them.
- **Never deduplicate events.** `events` prints what arrives, repeats included.
  OPC UA Part 5 §6.4.2 makes EventId unique per event, so a repeat is a server
  defect and hiding it would hide the finding.
- NodeIds are rendered in canonical form (`i=2253`, `ns=2;i=1001`) everywhere,
  never with the quotes `opcua::toString` adds. Use `FormatNodeId`.
- `write` and `browse` exit nonzero when the server answers with a Bad status.
  **An empty result must never stand in for an error.** `browse` used to return
  a bare empty vector when the Browse service answered Bad, so a refused node
  and a childless one printed identically — the exact class of misreport this
  tool exists to avoid. The status is now carried out of `BrowseNode` and
  surfaced with a hint; failed sub-browses in a `--recursive` crawl are marked
  per-node rather than rendering as leaves. Use `browseAll`, not `browse`: it
  follows continuation points, so large nodes are not silently truncated.
- Each debug flag enables full logging on its own; they select a destination,
  they do not modify `--debug`. Keying the log level off `--debug` alone made
  `--debug-stderr` a no-op (it chose the destination logs already went to).
  Note also that boolean long flags must strip exactly the two leading dashes:
  an old `substr(rfind('-') + 1)` stored `--debug-stderr` as `"stderr"`, so it
  never reached `SecurityOptions` — any hyphenated flag would break the same way.
- **An option that would change nothing is an error.** The security options were
  once accepted and ignored, so a user who passed a policy believed the
  connection was protected. `SelectSecurity` refuses such combinations.
- `subscribe` reports `SERVER-DELETED` only for what the server did. open62541
  calls the delete callbacks for our own clean-up and for a refused item too.
- A status code that is the server's *correct* answer but reads like a tool
  failure should carry a `Hint` explaining it (see `ExplainAttributeIdInvalid`).

## Transport

`opc.tcp://` only. `open62541` 1.5 ships no WebSocket transport, so `opc.wss://`
cannot be supported without writing a second client stack. Endpoints with a
WebSocket or HTTP scheme are rejected up front with an explanatory error — see
`docs/transport.md` before revisiting this.

## Verifying a change

Configure with `-DOPCUA_CLI_BUILD_TESTS=ON` and run `ctest --test-dir BUILD_DIR`.
The tests start the built program against a server inside the test process, so a
fix gets a test there. They need POSIX: on Windows the release workflow only
checks that the packaged program starts and needs no extra DLL.

For anything they do not cover, **verify against a real server**. A disposable
one is a few lines against the already-installed `open62541pp`:

```cpp
opcua::ServerConfig config(4855);
opcua::Server server(std::move(config));
// add variables under opcua::ObjectId::ObjectsFolder, then:
server.run();
```

Compile it directly against the vcpkg tree the build already produced:

```sh
V=build/vcpkg-make/vcpkg_installed/arm64-osx
c++ -std=c++23 -I$V/include server.cpp -o server $V/lib/libopen62541pp.a $V/lib/libopen62541.a \
  $V/lib/libssl.a $V/lib/libcrypto.a
```

To exercise `events`, give that server something to raise — drive it with
`runIterate()` in a loop instead of `run()` and trigger on a timer:

```cpp
opcua::Event event(server);
event.writeSourceName("TestSource").writeTime(opcua::DateTime::now())
     .writeSeverity(100).writeMessage({"en-US", "test event"});
event.trigger();  // origin defaults to ObjectId::Server, i.e. i=2253
```

Two things that will otherwise cost an hour:

- **You cannot make open62541 emit a null EventId.** `triggerEvent` always
  generates one and writes it over whatever you set, so the `<null>` path
  cannot be reproduced from the server side. Exercise it through `LocalTime`
  instead: it is optional on BaseEventType, so the select clause resolves but
  the instance has no value and the field arrives null. `<empty>` is reachable
  through a plain ByteString variable holding a zero-length value. The
  rendering is field-name agnostic, so both prove the EventId path.
- **Do not raise `outStandingPublishRequests` back to open62541's default of
  ten.** Closing the session deletes subscriptions, so every queued publish
  request returns BadNoSubscription and the client logs a warning for each —
  ten lines of noise on the stderr channel `events` uses for real problems.
  One request in flight loses nothing: the server queues notifications and
  answers a whole burst in one response.

Useful checks against any live server, since they exist on every one:
`i=2255` (NamespaceArray — an array read), `i=2254` (ServerArray), `i=85`
(Objects folder — an Object node, so `--attribute=Value` correctly fails, and
a non-notifier, so `events` on it correctly fails too).

Servers disagree about the EventNotifier attribute, so the pre-flight check in
`CheckEventNotifier` **warns and continues rather than failing**: a server may
refuse the read and still deliver events. The authoritative answer is the
server's CreateMonitoredItems status.

macOS has **no `timeout(1)`**; do not lean on it to bound a run. `watch` and
`events` have `--duration` and `--count` for exactly this reason.

### Telling a tool bug from a server bug

When output looks wrong, the question is whether these bytes arrived or whether
we invented them — and the answer is cheap. Without the security options the connection is **plaintext
OPC UA**, so a small logging TCP relay between `opcua-cli` and the server records
exactly what the server sent. No root, no `tcpdump`, and the stream carries
only our traffic. Run each invocation as its own TCP connection so run N pairs
with capture N, then search the stream for the raw bytes in question (an
EventId is its 8 bytes, `bytes.fromhex`).

Two things that decide whether the answer is worth anything:

- **Carry a control group through the same measurement.** Comparing "suspect"
  counts against "known-good" counts *from the same capture* cancels out
  whatever else is on the link. Proving a duplicated EventId appears twice
  means nothing until singly-delivered ones are shown to appear exactly once.
- **A control that reads impossibly is the finding, not a nuisance.** Events we
  certainly received cannot occur zero times in the stream that delivered them.
  If they do, the measurement is wrong; a readiness probe that opened an extra
  connection, for example, shifts every run against its capture by one.

## Releasing

The version is in `CMakeLists.txt` and nowhere else. A release needs its text in
`docs/releases/vX.Y.Z.md`; the workflow refuses a tag without one, or one that
does not match the version. The workflow pins vcpkg by commit, which fixes the
version of every dependency: raise `VCPKG_COMMIT` together with the local
checkout the change was tested with.

## Docs

`README.md` is the introduction; the details are in `docs/`: `commands.md`,
`output.md`, `span-context.md`, `transport.md`. Update them in the same change
whenever a flag, a command or an output convention changes.
