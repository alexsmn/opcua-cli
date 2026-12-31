# Trace context on a read

`read` can attach an OPC UA Part 26 §5.6.4 span context to its request, in
`RequestHeader.additionalHeader`. Use it to test what a server does with one.

open62541 has no Part 26 data types, so `SpanContextDataType` is encoded by hand
from the Part 6 rules. A server that reads it back correctly has therefore been
shown to work with an implementation that shares no code with it.

- `--span-context=TRACEID:SPANID` is the Part 26 entry. `TRACEID` is 32 hex
  digits, dashes optional, read as the text form of a Guid (8-4-4-4-12).
  `SPANID` is 16 hex digits, read as a big-endian `UInt64`. Leave either side
  empty to send zero for it.
- `--traceparent=VALUE` is the W3C entry, sent as you typed it. It may be sent
  together with the Part 26 entry:
  [Part 4 §7.33](https://reference.opcfoundation.org/Core/Part4/v105/docs/7.33)
  makes the header a list, and a peer must ignore keys it does not understand.
- `--dump-header` prints the encoded header as hex on stderr, so you can compare
  it with a capture or with another implementation.

```sh
# a known span context, with the bytes printed
opcua-cli read opc.tcp://localhost:4840 i=2255 \
  --span-context=4bf92f35-77b3-4da6-a3ce-929d0e0e4736:00f067aa0ba902b7 --dump-header
# both entries at once
opcua-cli read opc.tcp://localhost:4840 i=2255 \
  --span-context=4bf92f35-77b3-4da6-a3ce-929d0e0e4736:00f067aa0ba902b7 \
  --traceparent=00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01
```

## Guid text or raw bytes

An OPC UA Guid is not a plain array of 16 bytes.
[Part 3 §8.14](https://reference.opcfoundation.org/Core/Part3/v105/docs/8.14)
gives it four fields, and
[Part 6 §5.2.2.6](https://reference.opcfoundation.org/Core/Part6/v105/docs/5.2.2.6)
writes the first three little endian. Reading the same 32 digits as raw bytes
swaps bytes within the first eight. A server may accept that with a Good status
and record the request under the wrong trace. Part 26 v1.05.07 does not say which
reading is meant, so both ends have to agree on it. This tool uses the text form.
