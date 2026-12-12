# Networking

## Scope

Weave intercepts selected Winsock and Windows completion functions inside the current process. It is not a system-wide proxy or VPN. It implements SOCKS5 TCP CONNECT and UDP ASSOCIATE for IPv4 destinations; it does not provide a SOCKS server.

The application resolves its destinations and passes socket addresses to Winsock. Weave does not offer remote DNS for application hostnames. A configured proxy hostname is resolved to IPv4 locally within the connection timeout. A successful result is cached until the next configuration.

## Routing

IPv4 loopback (`127.0.0.0/8`), private (`10.0.0.0/8`, `172.16.0.0/12`, `192.168.0.0/16`) and link-local (`169.254.0.0/16`) destinations are passed directly. Traffic matching the numeric or already resolved proxy address and port is passed directly. Route checks do not resolve names. UDP multicast (`224.0.0.0/4`) is passed directly. IPv6 and other address families follow their original APIs rather than SOCKS5.

These rules are built in; the API does not provide a route list or multiple proxies. Passing traffic directly means it does not use the SOCKS server.

## TCP and UDP

For supported TCP connections, weave connects to the proxy, performs SOCKS5 negotiation and requests CONNECT. It supports the existing blocking and nonblocking connection paths. Proxy failures are reported through the intercepted socket operation or its completion path.

For supported UDP traffic, weave establishes a TCP control connection and requests UDP ASSOCIATE. Datagrams use the returned relay and carry SOCKS5 headers. When the control connection is lost, the worker periodically attempts to restore the association while the socket is still managed. Recovery of an application-level session depends on the application and proxy; weave cannot guarantee that previously sent datagrams are delivered or that an application automatically resumes.

During association setup or recovery, blocking UDP sends wait within the configured connection timeout. Nonblocking sends without an overlapped operation return `WSAEWOULDBLOCK` while the relay is unavailable. Overlapped sends can wait in a bounded queue and complete with the actual send result or an error.

Connected UDP accepts only the configured peer after decapsulation. A peek that encounters a different peer returns `WSAEWOULDBLOCK` without consuming the datagram. Domain names in UDP datagram headers are unsupported by the IPv4 receive path. A relay returned by UDP ASSOCIATE may still use a domain name.

SOCKS5 UDP fragmentation is unsupported. Packets with a nonzero fragmentation field are not decoded. The SOCKS server must support UDP ASSOCIATE and its relay must be reachable from the application.

## Intercepted APIs

| Area | Intercepted functions |
| --- | --- |
| Socket setup and identity | `connect`, `WSAConnect` without connect data or QoS, `bind`, `closesocket`, `getsockopt`, `getpeername`, `ioctlsocket` |
| Send and receive | `send`, `recv`, `sendto`, `recvfrom`, `WSASend`, `WSARecv`, `WSASendTo`, `WSARecvFrom`, `WSASendMsg`, `WSARecvMsg` |
| Extension function lookup | Synchronous `WSAIoctl(SIO_GET_EXTENSION_FUNCTION_POINTER)` for the two message APIs on datagram sockets |
| Readiness and notifications | `select`, `WSAPoll`, `WSAEventSelect`, `WSAAsyncSelect`, `WSAEnumNetworkEvents` |
| Completion and cancellation | `WSAGetOverlappedResult`, `CreateIoCompletionPort`, `GetQueuedCompletionStatus`, `GetQueuedCompletionStatusEx`, `GetOverlappedResult`, `GetOverlappedResultEx`, `CancelIoEx` |

Weave intercepts the exported `WSASendMsg` and wraps the two message extension pointers returned by supported lookups made after hook installation. Retrieve the pointers after starting Weave. `WSARecvMsg` preserves ancillary data on direct UDP receives. Ancillary data from the SOCKS5 relay describes the outer datagram and is discarded. A proxied `WSASendMsg` with ancillary data fails with `WSAEOPNOTSUPP`.

This list does not imply that every mode or combination of these APIs is supported. `ConnectEx`, Registered I/O (RIO), general IPv6 proxying and other networking stacks are outside the current scope. Check the application's actual networking path before relying on interception.

## Authentication

Weave supports SOCKS5 without credentials and username/password authentication. Supply both username and password, or neither. Weave uses plain SOCKS5. Credentials and proxied traffic on the connection to the proxy have no additional encryption from Weave. Application protocols such as TLS can still protect their own payloads.
