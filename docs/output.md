# Output

- **stdout carries only command output**, `--json` included. The client library's
  warnings and errors go to stderr. `--debug`, `--debug-stderr` and
  `--debug-file=PATH` each turn on the full log and choose where it goes:
  stdout, stderr or a file.
- **NodeIds** are printed as `i=2253` or `ns=2;i=1001` everywhere, so you can
  paste them into the next command.
- **Arrays** are printed element by element. `read` prints a `Type[count]` header
  and one numbered line per element:

  ```console
  $ opcua-cli read opc.tcp://localhost:4840 i=2255
  Value:      String[2]
    [0] http://opcfoundation.org/UA/
    [1] urn:open62541.server.application
  ```

  With `--json` the value is a JSON array with typed elements, and a `Count`
  field is added. `watch` prints an array on one line, as `[a, b, c]`.
- **Floating-point values** use the shortest form that reads back as the same
  number.
- **ByteStrings** are lowercase hex, cut at 64 bytes with the full length added.
  A zero-length one reads `<empty>`.
- **Events** are `Name=Value` pairs in the order you asked for. A value with a
  space or a quote in it is quoted and escaped. A field the server sent without a
  value reads `<null>`. With `--json` each event is one object,
  `{"Seq":N,"Fields":{…}}`. Everything about the subscription itself goes to
  stderr.
- **Status codes** open62541 has no name for are printed by severity, for example
  `Bad (vendor-specific) (0x80300000)`.

## Errors and exit codes

`write` and `browse` exit with 1 when the server answers with a Bad status.
`read` and `watch` print the status and carry on: a script must look at the
`Status` field, which `watch` prints only with `--json`.

`browse` never shows a server error as an empty node:

```console
$ opcua-cli browse opc.tcp://localhost:4840 "ns=99;i=424242"
error: browse failed: BadNodeIdUnknown (0x80340000)
hint:  The server has no node with this NodeId. Check the namespace index — ...
```

With `--json` a failed browse prints `{"nodes": [...], "Status": ..., "Hint": ...}`
instead of the bare array. In a `--recursive` listing, a node whose children
could not be listed is marked `!! browse failed: STATUS`, and has `childStatus`
in JSON.

Some correct answers look like a failure of the tool, and `read` explains them.
Reading `Value` of an Object node returns `BadAttributeIdInvalid`; a `Hint` line
then says that an Object has no value and what to read instead.
