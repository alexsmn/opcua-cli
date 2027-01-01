# Commands

```sh
opcua-cli browse ENDPOINT [NODEID|/Objects] [--recursive] [--depth=3]
opcua-cli read ENDPOINT NODEID [--attribute=Value]
                               [--span-context=TRACEID:SPANID] [--traceparent=VALUE] [--dump-header]
opcua-cli write ENDPOINT NODEID VALUE [--type=Int32]
opcua-cli endpoints ENDPOINT
opcua-cli watch ENDPOINT NODEID [--interval=1000] [--duration=SECONDS] [--count=N]
opcua-cli subscribe ENDPOINT NODEID[,NODEID...] [--duration=SECONDS]
opcua-cli events ENDPOINT [NODEID] [--duration=SECONDS] [--count=N] [--select=FIELD,...]
opcua-cli dump:nodeset ENDPOINT --output=FILE [--namespace=N] [--root=NODEID] [--max-nodes=N] [--values]
opcua-cli generate:nodeset FILE [--output=generated] [--namespace=Generated::OpcUa]
```

`ENDPOINT` is a URL such as `opc.tcp://localhost:4840`. Quote a NodeId that
contains a semicolon, or the shell cuts it there.

## read

Reads one attribute, `Value` unless `--attribute` names another. Three options
attach a trace context to the request; see [span-context.md](span-context.md).

## watch

Polls a node's Value and prints one sample per line, flushing each one. It runs
until interrupted unless you bound it: `--duration=SECONDS` stops after that much
time, `--count=N` after N samples, and with both it stops at whichever comes
first. `--interval` is the gap between samples in milliseconds. None of these is
`--timeout`, which limits connecting and each request.

```sh
# ten samples, a quarter of a second apart
opcua-cli watch opc.tcp://localhost:4840 "ns=2;i=41" --interval=250 --count=10
# whatever arrives in the next 30 seconds, as JSON lines
opcua-cli watch opc.tcp://localhost:4840 "ns=2;i=41" --duration=30 --json
```

## subscribe

Puts all the listed nodes on one subscription and counts the notifications for
each. `watch` shows that a node can be read; `subscribe` shows that the server
publishes it, also when it shares a subscription with others. The counts are
printed at the end, so always pass `--duration`. `SERVER-DELETED` beside a node
(`server_deleted` with `--json`) means that the server ended the subscription
during the run, so the count stops there.

```sh
opcua-cli subscribe opc.tcp://localhost:4840 "ns=2;i=41,ns=2;i=42" --duration=10
```

## events

Creates a subscription and a monitored item on the node's `EventNotifier`
attribute with an `EventFilter`, and prints one line per event. `NODEID` defaults
to `i=2253`, the Server object. `--duration` and `--count` work as in `watch`.

By default it asks for eight `BaseEventType` fields: `EventId`, `EventType`,
`SourceNode`, `SourceName`, `Time`, `ReceiveTime`, `Message` and `Severity`
([Part 5 §6.4.2](https://reference.opcfoundation.org/Core/Part5/v105/docs/6.4.2)).
`--select` replaces the list. A field is a browse path below `BaseEventType`:
`Message`, a namespace-qualified `2:VendorCode`, or a nested `2:Vendor/Code`.

```console
$ opcua-cli events opc.tcp://localhost:4840 --count=1
EventId=43db88e4d97e57bf53220cac05523184 EventType=i=2041 SourceNode=i=2253 SourceName=Server Time=2026-08-01T16:37:54Z ReceiveTime=2026-08-01T16:37:54Z Message="test event" Severity=500
```

Events are printed as they arrive, repeats included. A rejected subscription is
an error with a hint and a non-zero exit code:

```console
$ opcua-cli events opc.tcp://localhost:4840 i=85
error: Event subscription on i=85 rejected: BadNotSupported (0x803D0000)
  Hint: this node has no EventNotifier attribute, so it raises no events — the server rejected the request, the connection is fine.
  Every server exposes the Server object i=2253 as an event notifier; try that, or browse for a node whose EventNotifier has the SubscribeToEvents bit set.
```

## dump:nodeset

Crawls the address space breadth-first from `--root` (default `i=84`, the Root
node) along forward references. It writes a UANodeSet XML file with each node's
class, names, description, attributes and forward references, and the server's
namespace URIs.

- `--namespace=N` writes only the nodes of namespace `N`. The crawl still passes
  through the others to reach them.
- `--max-nodes=N` stops the crawl after N nodes (default 100000).
- `--values` adds each variable's current value as a comment. It is off by
  default because reading a variable may wait for a device.

## Options for every command

```
--username=USER, -u USER
--password=PASS, -p PASS
--timeout=SECONDS, -t SECONDS
--json, -j
--debug, -d
--debug-stderr
--debug-file=PATH
```

## Secured connections

```
--cert=FILE, --key=FILE     client certificate and its private key
--ca=FILE                   certificates to trust
--security-mode=MODE, -m    None, Sign or SignAndEncrypt
--security-policy=NAME, -s  Basic256Sha256, Aes128_Sha256_RsaOaep or Aes256_Sha256_RsaPss
```

`--cert` and `--key` are enough: the connection is then signed and encrypted,
with the best policy both sides support. The files may be PEM or DER.

```sh
opcua-cli read opc.tcp://plc.example:4840 i=2259 \
  --cert=client.pem --key=client.key --ca=server.pem
```

- **Without `--ca` the server's certificate is not checked**, and a warning says
  so. The file holds the CA that signed the server's certificate, or the
  certificate itself when it is self-signed.
  Revocation lists are not supported.
- The server has to trust your certificate. Many put an unknown one into a
  "rejected" folder, from which an administrator moves it to the trusted ones.
- The certificate has to name an application URI. This makes a suitable one:

  ```sh
  openssl req -x509 -newkey rsa:2048 -nodes -keyout client.key -out client.pem \
    -days 365 -subj "/CN=opcua-cli" \
    -addext "subjectAltName=URI:urn:example:opcua-cli" \
    -addext "keyUsage=digitalSignature,nonRepudiation,keyEncipherment,dataEncipherment" \
    -addext "extendedKeyUsage=clientAuth"
  ```

- With `--username` and no certificate the password is not encrypted, and a
  warning says so. With a certificate it always is. With
  `--security-mode=None` the server it is encrypted for is not checked, `--ca`
  cannot help there, and a warning says so too.
- An option that would change nothing is an error, for example `--ca` on an
  unsecured connection, and so is an empty value or an unknown option.

`endpoints` shows which modes and policies a server offers. It connects without
security, so it ignores these options.
