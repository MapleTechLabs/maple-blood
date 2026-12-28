# maple-blood

![OpenTelemetry for Blood: a flame graph dripping into a red pool](docs/banner.png)

Traces, logs and CPU profiles for [Blood](https://github.com/anomalyco/blood) programs, sent to [Maple](https://maple.dev) over OTLP/HTTP.

Experimental. It is pinned to Blood 0.0.25, a pre-alpha compiler that changes daily, and Blood's own TLS is unaudited.

It is one layer for `std.Log`, so spans and events from any library that uses `std.Log` are exported too.

## Install

Add this to `package.blood` (with a `workspace.blood`, `grants` go there), then run `blood pkg lock`:

```blood
deps: [
    Dep { name: "http", source: .Blood, caps: [.Clock, .Fs, .Net, .Process, .Random, .Scheduler] }
    Dep {
        name: "maple"
        source: .Git { url: "https://github.com/MapleTechLabs/maple-blood.git", tag: "v0.1.0", path: "maple" }
        caps: [.Clock, .Env, .Fs, .Net, .Process, .Random, .Scheduler]
    }
]
grants: [
    Grant { via: ["maple", "otel"], caps: [.Clock, .Env, .Fs, .Net, .Process, .Random, .Scheduler] }
    Grant { via: ["http", "schedule"], caps: [.Clock] }
    Grant { via: ["http", "tls"], caps: [.Fs] }
    Grant { via: ["http", "tls.io"], caps: [.Fs, .Net] }
]
```

## Use

```blood
pub fn main() -> u8 {
    provide { std.sys.Host, std.tasks.PoolTasks, std.Log.Null, http.DnsLookup } {
        let telemetry = maple.open(maple.Config { service_name: "checkout" })
        defer telemetry.close()
        provide { http.ClientFetch(telemetry.fetch_config()) } {
            maple.run(telemetry) { => provide { maple.Sink(telemetry) } { app() } }
        }
    }
}
```

The nesting matters. `http.ClientFetch` here belongs to the exporter; give the app its own client inside `maple.Sink`.
[`examples/checkout`](examples/checkout/src/main.blood) is a whole server.

| API                                    | What it does                                                                    |
| -------------------------------------- | ------------------------------------------------------------------------------- |
| `maple.span(name, fields) { => .. }`   | Span around a body that returns a `Result`; records the error as an exception   |
| `std.Log.with_span`, `std.Log.info`, … | Exported as they are. `with_span` marks a failure but cannot say which          |
| `maple.Spans.annotate(fields)`         | Adds attributes to the open span                                                |
| `maple.TracedApp`                      | Server span per request, named by route, joined to the caller's `traceparent`   |
| `maple.TracedClient`                   | Client span per request, sends `traceparent` and `tracestate`. No query strings |
| `telemetry.stats()`                    | Sent, dropped and failed counts, and the last error                             |
| `telemetry.exports()`                  | False when nothing is sent: the public ingest without an ingest key             |

## CPU profiling

`maple_profiling` samples the running program and links every sample to the span its task was in, so Maple shows a flame
graph for the service and for a single span. It is a package of its own because it contains C, which Blood makes you allow.

```blood
Dep {
    name: "maple_profiling"
    source: .Git { url: "https://github.com/MapleTechLabs/maple-blood.git", tag: "v0.1.0", path: "profiling" }
    caps: [.Clock, .Env, .Fs, .Net, .Process, .Random, .Scheduler]
    allow_ffi: true
    allow_callbacks: ["maple_prof_task"]
}
```

Provide `maple_profiling.Sampler` in `main` (which `needs { std.sys.Threads }`), then wrap the sink:

```blood
maple.run(telemetry) { =>
    maple_profiling.run(telemetry) { => provide { maple.Sink(telemetry) } { app() } }
}
```

- **Build with `blood build --symbols`.** Without it the profile has addresses instead of names, and Maple gets a warning log.
- It takes 100 samples per second of CPU time and sends a profile every 60 seconds and at shutdown. Change that with
  `maple_profiling.Config { hz, window_ms }`. An idle window sends nothing.
- Linux on arm64 and x86-64, and macOS on Apple silicon. It needs no privileges: it uses `SIGPROF`, not `perf_event_open`.
- Functions the compiler inlined count towards their caller. There are no source lines, and no heap profiles.
- It owns `SIGPROF` while it runs, and stays off if something else already does.

## Things to know

- **`fork` starts a new trace.** Read `maple.Spans.current()` before the fork and pass it to `std.Log.span_at`.
- **Handle `SIGTERM`, and open the watcher before `maple.run`.** Unhandled, the signal ends a Blood program without running
  `defer`, and what is queued is lost. On Linux a thread started before the watcher still dies of it, and `maple.run` starts one.
- **A trap (failed bounds check, overflow) ends the process at once.** The span it happened in and everything queued are lost.
- **Callbacks return values, not failures.** Write `{ => try work() }` and handle the `Result`.
- **Sampling** happens where a trace starts. Kept spans carry `tracestate: ot=th:…`, which Maple uses to scale counts. Do not swap in `otel.Sampler`: it keeps the opposite end of the trace ids.
- Metrics are not supported.

## Environment

The variables of Maple's [Effect SDK](https://github.com/MapleTechLabs/maple/blob/main/packages/effect-sdk/README.md#environment-variables)
apply: `MAPLE_INGEST_KEY`, `MAPLE_REGION`, `MAPLE_ENDPOINT`, `MAPLE_ENVIRONMENT`, `MAPLE_REPOSITORY_URL`,
`OTEL_EXPORTER_OTLP_ENDPOINT`, `OTEL_EXPORTER_OTLP_HEADERS`, `OTEL_SERVICE_NAME`, `OTEL_RESOURCE_ATTRIBUTES`,
`OTEL_TRACES_SAMPLER` and `OTEL_TRACES_SAMPLER_ARG`. `Config` wins over them.

## Develop

```sh
blood pkg fetch && blood check && blood lint && blood test
blood build checkout.main --symbols -o checkout
MAPLE_ENDPOINT=http://127.0.0.1:4318 ./checkout   # against `maple start`
```

## License

MIT
