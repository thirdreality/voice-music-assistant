# Vendored ESPHome Protocol Buffers

These `.proto` files come from
[aioesphomeapi](https://github.com/esphome/aioesphomeapi), the Python ESPHome
API library. They define the wire format Home Assistant uses to talk to
ESPHome devices over TCP port 6053.

## Pinned version

The two files are unmodified copies from
[aioesphomeapi v46.34.0](https://github.com/esphome/aioesphomeapi/tree/102a754f276bca92eda73a5d62bd460475a698df/aioesphomeapi)
at commit `102a754f276bca92eda73a5d62bd460475a698df`.

We vendor these files (rather than depending on the Python package's
download dir) so the C++ package builds independently of which Python
LVA package is enabled in defconfig — and so we can pin the on-the-wire
contract to a known commit even when the Python package version moves.

## Files

- `api.proto` contains the proto3 message and service definitions.
- `api_options.proto` defines the proto2 options for message IDs and other
  protocol metadata.

The C++ server advertises Native API 1.15. It reports voice features through
`DeviceCapabilitiesResponse.voice_assistant` and keeps the same flags in
`DeviceInfoResponse` for older clients. Only implemented features are advertised.

## When to bump

Bump these only when we deliberately want a newer ESPHome wire-protocol
revision. After any update:

1. Compare the `option (id)` values with `src/protocol/proto_ids.h` and
   update the message registry and handlers for any newly supported RPCs.
2. Rebuild the C++ package to regenerate the protobuf sources, then run
   `python3 test/run_target_test.py test/voice_owner.cpp` and
   `python3 test/run_target_test.py test/music_queue.cpp` from the package directory.
3. Record the upstream commit here and the version in the package README
   and third-party notices.

## License

MIT. See [the upstream notice](../THIRD_PARTY_NOTICES.md#aioesphomeapi).
