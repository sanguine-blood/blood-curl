# blood-curl

An `http.Client` for [Blood](https://github.com/anomalyco/blood) on the system's libcurl. A program written against `needs { http.Client }` gets the operating system's TLS, certificate store and HTTP/2 by changing one `provide`. Blood's own client speaks TLS 1.3 only, with cryptography that its authors call unaudited.

It runs on macOS and Linux and needs libcurl 7.80.0 or newer, built on OpenSSL or LibreSSL, with its headers. The command line tools for macOS have them. On Ubuntu they are in `libcurl4-openssl-dev`. The [changelog](CHANGELOG.md) names the release of Blood that each version was tested with.

## Install

Copy the dependencies and the grants to your `package.blood` and run `blood pkg lock`. In a workspace the grants belong in `workspace.blood`.

```blood
Package {
    name: "fetch"
    entry: "fetch.main"
    deps: [
        Dep { name: "curl", source: .Git { url: "github:sanguine-blood/blood-curl@v0.1.0" }, caps: [.Clock, .Env, .Fs, .Net, .Process, .Random, .Scheduler], allow_ffi: true }
        Dep { name: "http", source: .Blood, caps: [.Clock, .Fs, .Net, .Process, .Random, .Scheduler] }
    ]
    grants: [
        Grant { via: ["http", "schedule"], caps: [.Clock] }
        Grant { via: ["http", "tls"], caps: [.Fs] }
        Grant { via: ["http", "tls.io"], caps: [.Fs, .Net] }
    ]
}
```

## Use

```blood
/// Prints the page at a URL.
namespace fetch

pub fn main() -> u8 {
    provide { curl.Host } {
        print_page(std.os.args().get(0) ?? "https://example.com/")
    }
}

/// Works with any `http.Client`.
fn print_page(url: str) -> u8 needs { http.Client, std.sys.Stdio } {
    let why = try {
        let page = http.Client.get(url)?.filter_status_ok()?
        std.sys.Stdio.write_out(page.text()?)?
        return 0
    } catch {
        // The full error can include a URL with credentials.
        http.ClientError.Request { kind: .InvalidUrl { .. }, .. } => "invalid URL"
        http.ClientError.Request { kind, .. } => "$kind"
        http.ClientError.Response { status, kind, .. } => "HTTP $status: $kind"
        std.sys.IoError { .. } => "could not write the page"
    }
    std.sys.Stdio.eprintln(why)
    1
}
```

This is `examples/fetch`. In a checkout, `blood pkg fetch` gets what it depends on and `blood run fetch.main -- https://example.com/` runs it.

The [release downloads](https://github.com/sanguine-blood/blood-curl/releases/latest) include the source and both compiled examples for macOS and Linux. Verify the archive against `SHA256SUMS`, extract it, and run `bin/fetch https://example.com/` or `bin/fetch-proxied https://example.com/`. Both use the system's libcurl.

## Settings

`curl.Host` accepts `https` and public addresses only, and uses no proxy. For anything else, provide `curl.System` and `curl.ClientWith(config)` in its place:

```blood
/// Prints the page at a URL by way of the proxy that the environment names, if there is one.
namespace fetch.proxied

pub fn main() -> u8 needs { std.sys.Env } {
    let config = curl.Config { proxy: curl.Proxy.from_env().with_bypass(["intranet.example"]) }
    provide { curl.System, curl.ClientWith(move config) } {
        fetch.print_page(std.os.args().get(0) ?? "https://example.com/")
    }
}
```

This program is in `examples/fetch` too, as `fetch.proxied.main`. It needs `std.sys.Env` for `Proxy.from_env()` alone. Programs that already provide `std.sys.Host` and `std.tasks.PoolTasks` can provide `curl.Native` directly alongside `curl.Client` or `curl.ClientWith(config)` instead of `curl.System`; providing a client in a helper function outside `main` requires `needs { curl.Native, std.sys.Poll }` and `ffi: Ffi {}` in that package. These are the fields of `curl.Config`:

| Field | Default | Meaning |
| --- | --- | --- |
| `allow_http` | `false` | Allows `http://` URLs. |
| `allow_private_ips` | `false` | Allows addresses that are not public, such as `127.0.0.1` and `10.0.0.1`. A host name is judged by the address that is about to be dialled. Behind a proxy only an address in the URL can be judged. |
| `proxy` | `Proxy.none()` | `Proxy.url(...)` takes the URL of an HTTP, HTTPS or SOCKS proxy. `Proxy.from_env()` goes by `https_proxy`, `http_proxy`, `all_proxy` and `no_proxy`. `with_http(...)` and `with_https(...)` set per-scheme proxies, and `with_bypass([...])` adds hosts to reach directly. |
| `ca_file` | `.None` | A PEM file of certificate authorities to trust in place of the system's. |
| `identity` | `.None` | The PEM files of a client certificate and its key. |
| `min_tls` | `.Tls12` | `.Tls13` refuses TLS 1.2. |
| `http_version` | `.Auto` | HTTP/2 when the server offers it over TLS, otherwise HTTP/1.1. `.Http1` never uses HTTP/2. |
| `user_agent` | this library and its version | The `User-Agent` of requests that do not set their own. Empty sends none. |
| `max_idle` | `16` | How many idle connections are kept for reuse, over all servers together. None is used after 90 seconds. |

`execute_all` opens connections of its own for each batch. It neither uses nor fills the ones that are kept.

Redirects, retries, decompression, cookies and bearer tokens are layers of `http` and work on top of this client, as in `provide { curl.Host, http.Client.Redirects(http.RedirectConfig {}) }`.

## Sent once

A `POST` is not sent again once the server may have received any of it, unless the server says that it did not look at it. If the connection breaks before the answer, the call fails with `RequestError.Transport` and a message that says so, unless `http.Client.Retry` is there with `retry_non_idempotent`. Methods that are safe to repeat, such as `GET` and `PUT`, get one more try if the connection was an old one.

A request with the header `Connection: close` has a new connection to itself, which is closed afterwards. Use it for one that must not run twice and should not fail because an old connection has just died.

## Limits

There is no support for HTTP/3, WebSockets, streaming uploads, Unix sockets or Windows.

On macOS an open response or an idle connection takes five file descriptors, and a connection of `execute_all` up to three. A process can have 256 unless it raises that limit. Pass a `max_in_flight` of 64 or less when the requests go to many servers.

On macOS, and on Linux with a libcurl before 8.8, a child process inherits two descriptors of each open response and idle connection. They belong to libcurl and carry no data.

If an HTTP/2 connection breaks during a batch, each request that is sent again opens a connection of its own, up to 64 to a server at a time.

A server or proxy that keeps libcurl busy with what is no part of an answer is cut off. Until then the rest of its batch waits, whatever the limits on time say. That is over within a few tenths of a second on Linux and takes up to 2 seconds on macOS. With libcurl 8.1 to 8.6, such as the 8.5 in Ubuntu 24.04, it can take 20 seconds. Several such connections add up.

A server that sends such things in small portions, or mixes enough of an answer in between, is not cut off. It can slow its batch down until its own request ends. That can be up to 10 seconds after its limit on macOS, and up to 40 with libcurl 8.1 to 8.6. So set limits, and keep requests to servers that you do not trust out of the batches of others. In gVisor, which does not count the bytes of a connection, only floods of TLS messages are cut off.

An `https` answer that says nowhere how long it is has to end with TLS's own goodbye. Without that the call fails with `RequestError.BodyRead`, because somebody on the way may have cut the answer short.

With a libcurl before 8.1, an answer over HTTP/2 that has no `Content-Length` can count as complete although its connection broke down in the middle of it. That takes a server that breaks the protocol, or a batch in which other answers from the same server were given up with many megabytes of them still on the way. With a libcurl before 7.88, several large uploads in a batch to one HTTP/2 server can stop on the way until a limit ends them. `http_version: .Http1` avoids both.

Header values, bodies and proxy passwords moved into `ClientWith` are overwritten before their memory is freed (call `Proxy.wipe` or `Config.wipe` if you clone or discard a config early), except in the buffers of the TLS library. With a libcurl before 8.12, such as the one in macOS, the headers of HTTP/2 requests stay behind too. `http_version: .Http1` avoids that.

If the variable `SSLKEYLOGFILE` is set, libcurl writes the keys of TLS connections to the file that it names, and whoever has them can read what was sent.

Everything in a program that uses libcurl shares its settings. After the first request here, libcurl overwrites what it frees for its other users as well, a `curl_global_init_mem` of theirs has no effect, and on macOS neither has `CURL_SSL_BACKEND`. If one of them started libcurl earlier, the copies of secrets that curl makes are not overwritten. Before 7.84, libcurl cannot be started by two threads at once, so do not let another part of the program start it during the first request.

## Licence

MIT, see [LICENSE](LICENSE).
