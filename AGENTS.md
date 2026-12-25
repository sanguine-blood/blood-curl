# blood-curl

An `http.Client` for Blood on the system's libcurl, 7.80.0 or newer. The package and its namespace are called `curl`, and `workspace.blood` pins the toolchain. `blood guide` explains the language and `blood guide ffi` the C boundary.

## Commands

```sh
scripts/gates.sh            # all of these and a few checks of its own, side by side
blood check
blood lint curl fetch tls-check
bandage
blood test                  # also with --release, --asan, --tsan and --ubsan
scripts/tls-test.sh         # takes the options of `blood build`, such as --asan
scripts/shortage-test.sh
```

A change is finished when `scripts/gates.sh` passes. Below the verdicts it names what could not be checked on this machine. `blood check` does not lower code, so it misses what `blood test` finds. The address sanitizer looks for leaks on Linux only.

`scripts/tls-test.sh` needs `openssl` and a `python3` that can serve TLS 1.3. `OPENSSL` and `PYTHON` name others than those in `PATH`.

No gate has an old libcurl. On Linux, `LD_LIBRARY_PATH` runs the tests and the TLS script with another one. Build that with OpenSSL, nghttp2, `--enable-ipv6` and `--with-ca-path=/etc/ssl/certs`. In a container without IPv6, `configure` would leave it out, and two tests fail without it. Two checks of the TLS script are skipped without the directory. Before 7.81, libcurl loses a socket from its table when it runs out of memory in `singlesocket`. `scripts/shortage-test.sh` overlooks leaks from there with such a release. Only a release as old as 7.80 shows whether the guard against `SIGPIPE` in `c/engine.c` and the end of a paused transfer in `c/transfer.c` still work.

`scripts/shortage-test.sh` speaks HTTP/1.1 only. Over HTTP/2, libcurl 8.18 can crash inside nghttp2 1.68 when memory runs out, without the shim having a part in it.

## Layout

- `c/` holds what only C can do: curl's callbacks, its variadic `setopt`, and one descriptor that is ready when any socket of a multi handle is. `c/shim.h` says what each call promises. Decisions are made in Blood.
- `c/watch.c` is the thread that ends floods, one for the whole process. The first transfer starts it. It stays, and sleeps while nobody is in a call into curl.
- `client.blood` has the two layers. `store.blood` keeps open responses and their handles, `pool.blood` idle engines.
- `flight.blood` is one request on a `transfer.blood` handle, and never waits. `exchange.blood` gives it an `engine.blood` to itself and waits for it. `batch.blood` runs many on one engine.
- `request.blood` checks a request and turns it into libcurl options, with `proxy.blood` for the way there and `tls.blood` for certificates and versions. `head.blood` reads the answer's head, `failure.blood` maps what went wrong to `http.ClientError`.
- `address.blood` reads addresses and blocks of them. The check for private addresses is in `c/dial.c`, where the address is known that will be dialled.
- `loopback_tests.blood` is the scripted server that the tests use, on a free port of a loopback address. In a batch a request can get the connection that another has just left, so a script has to be ready for that one too. A test of something that has to happen in time uses `on_time` in `timing_tests.blood`, which repeats a run that came too late. If the limit under test is the one on the total, it also repeats a run that this limit ended, since that can happen before the run gets to its point. One that has to wait for the server asks `Loopback.reads`, `Loopback.closes` or `Loopback.plays` instead of guessing how long that takes.
- `parity_tests.blood` sends the same requests and answers through `http.ClientFetch` and through this client. Whatever comes out differently on purpose is a row of `differences` there, with the reason. Anything else fails the test, which can happen after an update of `http` or libcurl.
- `scripts/tls-test.sh` makes certificates, starts the servers of `scripts/tls-check/server.py` and runs the client in that folder against them. A new case for a certificate or a TLS version is a line in `scripts/tls-check/cases.blood`. `repeats.blood` has the requests whose connection lets them down. `ends.blood` has the answers that are cut short or come after a flood, a client that ends after a server gave up its connection, and a request that runs out of time before it can be sent again. `lookup.blood` has the requests that are given up during a name lookup. Each C file there is loaded into the client for a run of its own, in which it stands in for a function of the system, such as the clock in `nap.c` or `send` in `narrow.c`. At the end the script sends a secret in headers, bodies and proxy passwords, and fails if any of it is left in freed memory. `scripts/tls-test.sh --dev` shows who freed it.
- `scripts/shortage-test.sh` runs the C shim while each allocation fails in turn, while the system refuses to watch a socket, and with few file descriptors. It also finds descriptors that are left open or that a child process would inherit.
- `scripts/watch.c` tests `c/watch.c` and the turns of `c/engine.c` under the thread sanitizer and on connections of its own, on which curl reads and writes nothing. The gate `watch` builds and runs it. The floods in `flood_tests.blood` go through curl and come before the request. The only one after it is that of tickets in `scripts/tls-test.sh`, on Linux. No gate floods a client in the middle of a body, which is where `flight_body` asks `flight_excuse`. A server for that would have to encrypt TLS records of its own making.
- `examples/fetch` has the two programs in the README. A gate compares them with the README, and its table of settings with `Config`.

## Invariants

- An engine belongs to one call at a time. No lock is held during a wait.
- Only `engine_sleep` waits. Call it through `engine_wait`, which checks the limit first, or check every limit yourself as `batch.blood` does. Nothing polls. The inner queue has to be asked on every turn, because a kqueue that has run empty still looks ready until then.
- Our code sends a request a second time only after `Failure.Stale`, on a new connection and if there is time left. `flight_failure` keeps that from a method that is not idempotent once anything may have been written. libcurl would repeat requests by itself, too. `request_repeats` switches most of that off. What remains is a request that the server says it did not look at, with `REFUSED_STREAM` or a goodbye that names an earlier one, and one that it wants with HTTP/1.1 instead. The shim asks `bc_transfer_may_go_out` before every connection. Of the requests that may have arrived and must not go out twice, that lets only those through that the server did not look at.
- Whether anything was written comes from curl's log, in `on_log`. `CURLINFO_REQUEST_SIZE` is always 0 in 8.7.1. Over TLS, to the server or to a proxy, the log misses a write that got stuck in the middle, so there a request that must not go out twice counts as written from `on_connected` on. Only the server's word that it did not look at the request takes that back.
- Before a request takes an old connection, `bc_engine_hung_up` looks whether the server has closed it. libcurl 8 does not notice that with HTTP/2.
- While bytes keep coming, a TLS library goes on with messages that say nothing, and curl with the answer to `CONNECT` or with frames of HTTP/2, so no limit is looked at. `on_tls_message` in `c/transfer.c` cuts off a connection on which a request gets 1000 messages of TLS in one call. It learns of them from curl's log, which has what the message callback of the TLS library reports. A callback of our own would take the place of curl's. The thread in `c/watch.c` has two rules more. One is for a connection that has sent more than 512 KB and still cannot carry a request. The other cuts off the connection that has sent the most in a call that has used two seconds of processor time and handed on less than one byte for a hundred that this one sent. The README names what stays below these numbers.
- That last rule is for what the log does not have. With LibreSSL these are alerts and empty records in TLS 1.3. With libcurl 8.1 to 8.6 it is any frame of HTTP/2, since these releases read a connection until they have all of one answer or 10 MB of it, and keep as much of each other one meanwhile. On an M5 Max that kept 8.5 silent for 1.2 seconds with a hundred answers of 10 MB, and for 1.8 with a hundred in 20,000 frames of 10 bytes, so these releases get 20 seconds. No other one was silent for more than a tenth of a second with such answers. No honest server may be cut off, on a slow processor either. Before you change a number, try a hundred large answers on one connection, answers in frames of one byte, and many small answers that each take a new TLS connection.
- The thread sees only calls between `bc_call_enter` and `bc_call_leave`, which have to go around everything that can make curl read or write. A new callback that hands on a body has to add its bytes to `heard`.
- A turn asks its queue for one socket at a time and begins with no other after 100 ms. What it has begun can take longer, and libcurl 8.18 serves every connection with waiting data in one call. Asked for several at once, the queue would give the same ones first in the next turn, and the rest would starve while those are busy. A call of more than a second does not count, so that the others are served before anybody looks at their limits.
- A socket is on its engine's list from `bc_dial` to `bc_socket_close`, and its number leaves it before that is free again. One that was cut off stays without a number, so that every request on it can say why it failed, until another connection with the same ends is up. Only the thread that uses the engine changes the list, under the lock in `c/watch.c`. No other lock is taken and nothing of curl's is called under that lock.
- An engine that is not `sound` any more takes no further request.
- In a batch, one request to each `https` server goes ahead. The others wait until it has a connection, since its TLS tells whether that can carry them too. They wait for a second at most, or for a quarter of the shortest time that one of them has to connect. If the first ends without a connection, one more goes ahead. `PIPEWAIT` is set only if the last connection to the server spoke HTTP/2. With any other, libcurl 8.18 can hold back every request until the one before it has its whole answer, and so it does with those that have been started when a server changes to HTTP/1.1.
- A limit in a batch is held against the moment when the last turn began. What came before that has been taken in, and what came during the turn gets another.
- The empty `Expect:` header comes first. It keeps curl from waiting for a 100 and from starting over after a 417.
- The age of an idle connection is measured with `Native.uptime_ns`, which counts the time that the computer sleeps. Every limit goes by `std.sync.wait_clock_ns`, which does not.
- Nobody waits for a name lookup. curl has `QUICK_EXIT` for that since 7.87. With an older one, a transfer that is freed during a lookup stays with its engine, and a thread frees both afterwards.
- The limits that callers set are ours to enforce. libcurl only gets a connect limit one second longer, since it divides that time between a host's addresses.
- Declare a C function that can return NULL with an `Option` result. Without it the program traps on NULL.
- libcurl looks for proxies in the environment unless `PROXY` and `NOPROXY` are both set, so every transfer sets them.
- A proxy's password goes to libcurl inside the `PROXY` URL. Older releases decode the one in `PROXYUSERPWD` again whenever a transfer has waited for a connection. No error may quote a proxy setting, and neither may a message of libcurl's that does. A control character in a login makes some releases do without the proxy, so `route_parse` refuses it.
- With a proxy, only its own address is exempt from the check for private ones, or its port if it has a name. libcurl never looks up a server's name for a proxy, because nobody would check what it finds. That is why `socks4` and `socks5` become `socks4a` and `socks5h`.
- Text that a server has a say in goes through `outside` before it gets into an error.
- `ca_file` has to shut out the system's own authorities. On macOS that takes `c/trust.c`, on Linux an empty `CAPATH`.
- The table in `c/dial.c` says the same as `http.is_private`, with three blocks more, which are `UNREACHABLE` in `address.blood`. A test compares the two, so an update of `http` can require a change there. The registry behind both is <https://www.iana.org/assignments/iana-ipv6-special-registry/>.
- Where a body ends is read from the final head by `http`'s own parser, in `head_framing`, which refuses a head that leaves it unclear. Releases of libcurl disagree about such heads. The shim refuses any `Transfer-Encoding` but `chunked` before that, since releases before 8.1 would undo it.
- A body without a length ends with its connection, which anybody on the way can close. OpenSSL 3 fails such a read unless TLS was ended first. LibreSSL does not, and curl takes the end for the end of the answer, so `bc_tls_part` looks for the server's goodbye and `flight_over` asks for it.
- libcurl before 8.1 reports success when nghttp2 gives up a connection in the middle of an answer. That happens after a protocol error, and in a batch once some 16 MB have arrived for requests that were given up. The log and `CURLINFO_ACTIVESOCKET` look the same as after a whole answer with a goodbye, so only the README warns of it.
- A security option goes through `transfer_number`, `transfer_text` or `transfer_header`, which fail the request if libcurl refuses it. Options are looked up by name at run time, so only a test finds a misspelt one.
- Header values and bodies are wiped before their memory is freed. libcurl does it for nghttp2 as well since 8.12, and before that the headers of an HTTP/2 request stay behind. A `Vec` that grows leaves its old content behind, and so does a pattern that takes a pair apart, such as `.Ok((a, b))`: reserve the room first, and use `let (a, b) = move pair`. `scripts/tls-test.sh` finds a copy that was missed.
- libcurl's codes and messages depend on its version and on the TLS library. When you meet a new one, add it to the table in `tls_tests.blood` as it was printed.
- The suite passes with `ulimit -n 256`, which is what a process on macOS gets by default. Each connection of the scripted server takes up to five descriptors there, three of them on libcurl's side.
- Tests and gates stay on this machine. Once `blood pkg fetch` has run they need no network, and they ignore any proxy in the environment.
- `package.blood` has the version. The README and `USER_AGENT` in `curl.blood` repeat it, which the gate `version` checks. Tests use `USER_AGENT`.
- `CHANGELOG.md` starts with `## Unreleased`, and every version has one section `## <version> - <date>`, with none newer than `package.blood`. A version's section begins, after a blank line, with `Tested with Blood <release>.` alone on its line, which is the Blood that the version was made with. A new pin in `workspace.blood` alone makes no version and leaves that line as it is. All the rest, under Unreleased as well, are lists under the headings `### Added`, `### Breaking`, `### Changed` and `### Fixed`. No other line begins with `##` or `### `, not even in a code block, but `####` is free. The gate `changelog` checks this, and that the version in `package.blood` has a section with an entry. The daily job that maintains the library goes by the same rules, and makes no release while one is broken.
- Files stay under 600 lines. The C compiles without warnings on both platforms, which a gate checks. `package.blood` does not ask for warnings, because its flags go into the build of every program that uses the library.
- No symbolic links in the repository. Blood neither loads nor fetches a package that has one, which is why `CLAUDE.md` is a file that imports this one.
- Comments and prose are never wrapped by hand.

## While it is being finished

This section goes when the work is done.

- The job is in `/Users/steve/dev/blood-work/handoff/blood-curl.md`. Read it whole before the first change, and again after a break or when your context was shortened.
- Write only here, in `/Users/steve/dev/blood-work/curl-work`, and at the end the report `/Users/steve/dev/blood-work/handoff/reports/blood-curl.md`. Everything else on this computer is read-only.
- Commit locally on the branch `build`. No push, no GitHub repository, no release, no ssh, no real accounts, no other model or agent service.
- Delete with `trash`, never `rm`. Stop only processes that you started, by their id.
- Put `bash /Users/steve/dev/blood-work/heavy.sh` in front of every command that keeps more than one core busy for more than a few seconds. Other agents share this Mac.
- Test first, and see each test fail. Never weaken a test or a check to make something pass.
