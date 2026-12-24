# YDB C++ SDK Metrics {#md_ydb-cpp-sdk_2client_2extensions_2solomon__stats_2README}

## What you can monitor

The `SolomonStats` extension collects metrics for NYdb::TDriver and its clients.

- Transport errors and requests in flight per host
- Endpoint discovery and the number of available endpoints
- Session pool size and the distribution of sessions across hosts
- Request latency and the size of queries, parameters and results

Add the `SolomonStats` component to your CMake project. After creating the
driver, either serve metrics over HTTP for Solomon or attach a registry
that your application exports to another system.

## Solomon monitoring

### Configure the collector

In Yandex's Solomon monitoring service,
[create a project, cluster and service](https://wiki.yandex-team.ru/solomon/howtostart/).
Enter bare hostnames in **Cluster hosts** and use the same port on every host.

| Setting | Value |
| --- | --- |
| Monitoring model | `PULL` |
| URL path | `/stats` |
| Interval | 10 seconds |
| Port | The HTTP port passed to the extension |

### Start the HTTP server

NSolomonStatExtension::TSolomonStatPullExtension serves JSON at `/stats`.
This example listens on the loopback address. For a remote collector, use
a local interface it can reach. Replace the three labels with your Solomon
project, service and cluster IDs.

```cpp
#include <ydb-cpp-sdk/client/driver/driver.h>
#include <ydb-cpp-sdk/client/extensions/solomon_stats/pull_client.h>

void EnableSolomon(NYdb::TDriver& driver) {
    using TExtension = NSolomonStatExtension::TSolomonStatPullExtension;
    TExtension::TParams params("127.0.0.1", 8765, "my-project", "my-service", "my-cluster");
    driver.AddExtension<TExtension>(params);
}
```

If the server cannot bind to the configured address and port, the extension
throws `TSystemError`.

## Use an existing registry

To export metrics through your own monitoring system, pass your
`NMonitoring::TMetricRegistry` to NSolomonStatExtension::AddMetricRegistry().
The driver keeps a shared reference to the registry in this example.

```cpp
#include <ydb-cpp-sdk/client/extensions/solomon_stats/pull_connector.h>

void AttachRegistry(NYdb::TDriver& driver,
                    std::shared_ptr<NMonitoring::TMetricRegistry> registry) {
    NSolomonStatExtension::AddMetricRegistry(driver, registry);
}
```

The overloads also accept a `TAtomicSharedPtr` or a raw pointer. If you pass a
raw pointer, keep the registry alive until the driver shuts down.

## Metric names

| Sensor | What it measures |
| --- | --- |
| `TransportErrorsByYdbHost` | Transport errors per host |
| `Grpc/InFlightByYdbHost` | Requests in flight per host |
| `Discovery/FailedTransportError` | Discovery requests that failed due to transport errors |
| `Endpoints/Good` | Available endpoints |
| `Request/Latency` | Client-side latency of a single request in milliseconds, excluding retries |
| `Request/ParamsSize` | Query parameter size in bytes |
| `Request/QuerySize` | Query text size in bytes |
| `Request/ResultSize` | Response size in bytes |
| `SessionBalancer/Variation` | Coefficient of variation of the session count across hosts |
| `Sessions/InPool` | Sessions in the pool |
| `Sessions/SessionsLimitExceeded` | Rate at which the client reaches its session limit |
| `SessionsByYdbHost` | Sessions per host |
