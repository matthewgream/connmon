# connmon

Connectivity monitor. Periodically checks that a host is reachable and its
inbound access is intact, and publishes the results as structured JSON to an
MQTT broker.

One of a small family of single-binary MQTT monitor daemons that share a common
structure and config convention:

- **hostmon** — this host's system + platform metrics
- **connmon** — outbound connectivity (UPnP port maps, reachability, bandwidth, dynamic DNS)
- **trafmon** — per-interface network traffic counters (via SNMP)

## What it does

It runs up to four checks, three on independent timers and one at set times of day,
and emits an event for each:

- **`connectivity`** — HTTP HEAD a URL and report success + latency.
- **`upnp`** — ensure the configured inbound port-forward mappings exist on the
  local IGD/router (creates them if missing), so remote SSH/HTTP keeps working.
- **`cloudflare`** — dynamic DNS: keep a Cloudflare DNS record pointed at the
  host's current public IP.
- **`performance`** — bandwidth: download and upload speed against Cloudflare's
  speed test, with latency at rest and under load, at set times of day.

Plus lifecycle events `startup` / `shutdown` and a periodic `heartbeat`. Any of
the checks can be omitted from the config to disable it.

## Build

Single C source (`connmon.c`) with headers in `include/`; no runtime deps
beyond an MQTT broker (UPnP/HTTP/Cloudflare are done over the network).

    make                    # native build
    make armhf              # cross-compile for 32-bit ARM (armhf)
    make format             # clang-format the source
    make test               # build and run against the local .cfg
    make latency            # run the log-latency analyser (see below)
    make clean

## Install

**Host-specific config convention:** the Makefile installs
`connmon.<hostname>.cfg` if it exists, otherwise falls back to the generic
`connmon.cfg`. Keep one config per deployment host (e.g. `connmon.bastu.cfg`)
beside the documented default `connmon.cfg`; they are git-ignored, since they
hold secrets (the Cloudflare token).

    make install-dev          # native:  binary -> /usr/local/bin/connmon
                              #          config -> /etc/default/connmon
                              #          unit   -> connmon.service (enabled)
    make install-dev-armhf    # same, from the armhf cross-build
    make remove-dev           # uninstall

Runs as the systemd service `connmon.service`; runtime config is
`/etc/default/connmon`.

## Configuration

Every setting is a config-file `key=value` **and** an equivalent `--key value`
command-line flag. `--config <file>` selects the file (default `connmon.cfg`).

### MQTT (common to hostmon / connmon / trafmon)

| key | default | meaning |
|---|---|---|
| `mqtt-server` | `mqtt://localhost` | broker URL |
| `mqtt-client` | `connmon` | client id |
| `mqtt-topic-prefix` | `system/connect` | base topic |
| `mqtt-tls-insecure` | `false` | skip TLS cert verification |
| `mqtt-reconnect-delay` | `5` | reconnect backoff start (s) |
| `mqtt-reconnect-delay-max` | `60` | reconnect backoff cap (s) |

### connmon-specific

| key | default | meaning |
|---|---|---|
| `heartbeat-period` | `60` | heartbeat interval (s) |
| `connectivity-check-period` | *(off)* | reachability check interval (s) |
| `connectivity-url` | *(none)* | URL to GET |
| `upnp-check-period` | *(off)* | UPnP mapping check interval (s) |
| `upnp-service[n]` | | mapping `n` description |
| `upnp-port-external[n]` | | external (WAN) port |
| `upnp-port-internal[n]` | | internal (LAN) port |
| `upnp-protocol[n]` | | `tcp` / `udp` |
| `cloudflare-check-period` | *(off)* | dynamic-DNS check interval (s) |
| `cloudflare-dns-name` | | DNS record to update |
| `cloudflare-zone-id` | | Cloudflare zone id |
| `cloudflare-token` | | Cloudflare API token |
| `performance-check-times` | *(off)* | local times of day to run, e.g. `05:00,17:30` |
| `performance-url` | `https://speed.cloudflare.com` | speed test server |
| `performance-duration` | `10` | seconds each way (4–60) |
| `performance-streams` | `6` | connections at once (1–16) |

A check is enabled only when its `*-check-period` (and required fields) are set;
`upnp-*[n]` entries are 1-indexed and repeatable.

`performance` runs at each listed time (local, `HH:MM`), or up to 5 minutes
late (a check running long, or connmon starting just after); a time missed by
more is skipped for that day. Each run moves a lot of data, about
`duration × speed` each way: 10 s at 250 Mbit/s is ~300 MB each way, and at
1 Gbit/s ~1.2 GB. The first 2 s of each way are not counted, while the
connections speed up. The result is the spare capacity of *this host* at that
moment: other traffic on the link lowers it, and a slow host can be the limit.
On a weak CPU (e.g. a Raspberry Pi) use `performance-url=http://speed.cloudflare.com`,
since HTTPS can cost more CPU than the test has. A stop during a run abandons
it, and nothing is published.

## Output (MQTT)

Publishes each event to **`<mqtt-topic-prefix>/<hostname>`**, retained (a subscriber has the latest at once - the
latest event, of whichever kind). Every message is a
JSON object with `timestamp`, `hostname`, `event`, `success`, `message`, plus
event-specific fields. `connectivity` carries `url`, and `http_code`,
`latency_ms` and `bytes` on a response, or `error` without one. `performance`
carries `url`, `colo` (the Cloudflare site), `latency_ms` and `jitter_ms` at
rest, `download_mbps`, `latency_down_ms` (median during the download),
`bytes_down`, the same for upload, and `error` on a failure; it is `success`
only if both ways completed without one.

```
$ mosquitto_sub -t 'system/connect/#'
{ "timestamp":1761738933, "hostname":"bastu", "event":"startup", "success":true, "message":"daemon started" }
{ "timestamp":1761738938, "hostname":"bastu", "event":"upnp", "success":true,
  "message":"1/1 succeeded - [1]: 'bastu-sshd-inbound' exists 192.168.0.226:22->…:9091 tcp" }
{ "timestamp":1761738938, "hostname":"bastu", "event":"connectivity", "success":true,
  "message":"connection to 'http://www.google.com' succeeded (HTTP 200, 151.497ms, 677 bytes)",
  "url":"http://www.google.com", "http_code":200, "latency_ms":151.497, "bytes":677 }
{ "timestamp":1796426451, "hostname":"workshop", "event":"performance", "success":true,
  "message":"download 236.8 Mbit/s (latency 17.8 ms), upload 235.9 Mbit/s (latency 17.4 ms), latency 10.3 ms (jitter 0.4 ms) at rest, via ARN, 250 MB",
  "url":"https://speed.cloudflare.com", "colo":"ARN", "latency_ms":10.3, "jitter_ms":0.4,
  "download_mbps":236.8, "latency_down_ms":17.8, "bytes_down":122510029,
  "upload_mbps":235.9, "latency_up_ms":17.4, "bytes_up":127401984 }
{ "timestamp":1761738999, "hostname":"bastu", "event":"heartbeat", "success":true,
  "message":"daemon active (1)", "upnp_enabled":true, "upnp_mappings":1 }
```

## Companion tool: `analysis/latency.js`

Parses `connmon`'s journal and prints connectivity-latency percentile tables
(per-day and time-of-day histogram):

    journalctl -u connmon | analysis/latency.js
    # or:  make latency

## License

CC BY-NC-SA 4.0 — see [LICENSE](LICENSE).
