# Transport

Only `opc.tcp://` works. `opc.wss://`, `opc.ws://`, `wss://`, `ws://`, `https://`
and `http://` endpoints are refused before connecting, with an explanation.

- open62541 1.4, which this tool is built on, has no WebSocket transport for a
  client, and open62541pp adds none.
- A WebSocket endpoint often carries the JSON encoding of OPC UA (subprotocol
  `opcua+uajson`), which is a different wire format from the binary one this tool
  speaks. Supporting it would take a second client, not an option.

If a server's `opc.tcp://` port is not reachable from your machine, tunnel it:

```sh
ssh -L 4840:localhost:4840 HOST
opcua-cli read opc.tcp://localhost:4840 i=2255
```
