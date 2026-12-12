# Logging

## Receive Records

Set `log_callback` and optionally `log_context` in `WeaveOptions`. With no callback, records are not delivered and weave does not create a log file. The host chooses the storage, formatting and retention policy.

```cpp
#include <cstdio>
#include <weave.h>

void __cdecl OnLog(const weave::LogRecord* record, void* context) {
    auto* output = static_cast<FILE*>(context);
    std::fprintf(output, "[%u] %s: %s\n", record->level, record->source, record->message);
}

// before Configure:
// options.log_callback = OnLog;
// options.log_context = stderr;
```

A dedicated writer thread invokes the callback outside networking locks. The record and its string pointers are valid only for the callback; copy anything needed later. Keep the callback, its module and context alive until `Stop` succeeds. Keep the callback short; do not wait for network threads, call lifecycle functions, or allow exceptions to cross its boundary.

## Record Fields

| Field | Meaning |
| --- | --- |
| `size` | Size of `WeaveLogRecord`. |
| `level` | A `WEAVE_LOG_*` severity. |
| `process_id`, `thread_id` | Process and producer thread identifiers. |
| `timestamp_utc_100ns` | UTC time in Windows FILETIME units: 100 ns intervals since 1601-01-01 UTC. |
| `source` | `weave` for library messages, `host` for messages submitted by the application. |
| `file`, `line` | Source location for library messages; host messages use an empty filename and line 0. |
| `message` | Null-terminated message text. |

## Levels and Queue

Levels in order are `TRACE`, `DEBUG`, `INFO`, `WARN`, `ERROR`, then `OFF`. Configure a threshold in `log_level` or change it with `SetLogLevel`; the next start resets it to the configured value. Use `WriteLog` to submit host messages at a chosen level. Calls from the callback itself are suppressed to avoid recursion.

The queue holds up to 1,024 pending records. When it reaches 960, new `TRACE`, `DEBUG` and `INFO` records are dropped, leaving 64 slots available for `WARN` and `ERROR`. At full capacity, new warnings and errors are dropped too. The writer reports both counts in `event=logger.dropped` as `normal` and `warn_error`. Slow callbacks can delay delivery and shutdown. Some internal logging failures are reported through Windows debugger output.

## Troubleshooting

- **TCP connection fails.** Enable `DEBUG` and follow the `connection` ID from `tcp.connect.start` to `tcp.connect.failed` or `tcp.connect.completed`. Check `stage` and `wsa_error`. A nonzero `socks_rep`, when present, is the proxy's SOCKS5 reply code.
- **UDP stops flowing.** Follow the `flow` ID through `udp.associate.pending`, `udp.associate.failed` and `udp.associate.ready`. The `generation` in a ready record identifies the newly established relay association.
- **UDP uses duplicated socket handles.** At `DEBUG` level, `udp.duplicate` reports the new handle's `flow` ID and its shared `socket_id`. Send and receive counters are per handle, so check the receive flow separately when the application sends and receives through different handles.
- **UDP sends are delayed.** Check `send_queue_max_wait_ms` in `udp.summary` for the largest local queue wait among sends that reached relay setup during the interval. Compare it with association timings and `udp.send.queue_full`. The queue metric covers local waiting; it does not measure network latency.
- **A destination bypasses the proxy.** Look for `tcp.route` with `route=direct` and check whether the application uses an intercepted API. See [Networking](networking.md#routing).
