# Weave

Weave adds SOCKS5 proxy support to Windows x64 applications. It intercepts Winsock calls in the host process and provides a C API with C++ wrappers. 

[Droute](https://github.com/snowluwu/droute) uses Weave :3

## Proxy support

Weave supports SOCKS5 `CONNECT` and `UDP ASSOCIATE` for supported IPv4 traffic, including selected asynchronous Winsock and IOCP paths. UDP requires a SOCKS5 server with a reachable UDP relay. IPv6 and traffic outside the supported paths can go directly. See [Networking](docs/networking.md) for routing rules and API coverage.

## Quick start

1. Download the SDK from [Releases](https://github.com/snowluwu/weave/releases) or [build it from source](docs/builds-and-releases.md).
2. Include `weave.h`, link `weave_proxy.lib`, and deploy the matching `weave_proxy.dll` beside the executable.
3. Call `weave::Configure` and `weave::Start` from normal application code before networking begins. See the [C++ example](docs/getting-started.md#start-and-stop).

> [!IMPORTANT]
> Call lifecycle functions outside `DllMain` and other loader-lock contexts. The host manages Winsock and its own sockets. Close managed sockets and finish pending I/O before calling `Stop`.

## Documentation

| Guide | Covers |
| --- | --- |
| [Getting started](docs/getting-started.md) | Build, link and run Weave |
| [API reference](docs/api.md) | Options, return values and exported functions |
| [Lifecycle](docs/lifecycle.md) | Startup, shutdown and ownership |
| [Networking](docs/networking.md) | Routing, supported APIs and limitations |
| [Logging](docs/logging.md) | Callbacks, record fields and troubleshooting |
| [Builds and releases](docs/builds-and-releases.md) | Versioning and SDK contents |

## License

Weave is licensed under [GPL-3.0](LICENSE). It uses [MinHook](https://github.com/TsudaKageyu/minhook), whose license is included as `licenses/MinHook.txt` in the SDK.
