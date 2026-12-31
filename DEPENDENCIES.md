# Dependencies

The C++ dependencies, acquired three different ways. The split is not
arbitrary — it follows what each dependency actually is.

| Dependency | Version | Acquired by |
|---|---|---|
| nlohmann/json | 3.12.0 | vcpkg manifest |
| nlohmann/json-schema-validator | 2.4.0 | vcpkg manifest |
| OpenSSL | 3.6.4, port version 1 | vcpkg manifest, linked into the shared library only |
| Catch2 | 3.16.0 | vcpkg manifest, or fetched from source |
| socket.io-client-cpp | 3.1.0+3b7be7e (unreleased `master`, 2025-08-28) | fetched from source archives, pinned commit and SHA-256, patched to verify the server's certificate, for the shared library only |
| REAPER extension SDK | REAPER 7.80 headers | located, or cloned on request |
| CEF | 154.0.28+chromium-154.0.8037.58 | located, or downloaded on request |

Every version is pinned exactly. Nothing here resolves to "whatever is newest".

## vcpkg

`vcpkg.json` is the manifest. It carries a `builtin-baseline` — a fixed vcpkg
registry commit — plus `overrides` that pin each port to one version and port
version, so two machines configuring the same commit get the same libraries.

CMake needs the vcpkg toolchain file before `project()` runs. Give it one of:

```sh
cmake -S . -B build -DSESH_AI_VCPKG_ROOT=/path/to/vcpkg
```

```sh
export VCPKG_ROOT=/path/to/vcpkg
cmake -S . -B build
```

```sh
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=/path/to/vcpkg/scripts/buildsystems/vcpkg.cmake
```

With a toolchain in play, vcpkg installs the manifest into `vcpkg_installed/` at
configure time. To get vcpkg itself:

```sh
git clone https://github.com/microsoft/vcpkg.git
./vcpkg/bootstrap-vcpkg.sh      # bootstrap-vcpkg.bat on Windows
```

**Configuring without vcpkg works.** Dependencies are then looked up on the
system, and configuration reports what it did and did not find rather than
failing. This matters for the test suite: a contributor with nothing installed
can still build and run it, because the REAPER-independent logic is compiled into
the test binary directly and needs none of these.

What it does not allow is building the extension itself. The shared library target
is created only when every prerequisite is present — sources under `src/`,
nlohmann/json, nlohmann/json-schema-validator, OpenSSL 3, and the REAPER SDK — and
configuration lists whatever is missing and carries on without it. CI passes
`-DSESH_AI_REQUIRE_EXTENSION_LIBRARY=ON`, which turns the same situation into a
configuration failure, so a build with no library is impossible to ship by
accident and perfectly possible to work in.

CEF is the exception. It is acquired only once everything above is present, and
then a distribution that cannot be found or downloaded is a configuration error,
not a reason to skip the library. See the CEF section below.

## socket.io-client-cpp is not in the manifest

It used to be reachable as the `socket-io-client` vcpkg port, and the design
records it that way. That is no longer true. The port was removed from the vcpkg
registry along with `websocketpp`, the transport layer it depends on, which
upstream stopped maintaining. Neither port exists at the baseline pinned in
`vcpkg.json`, and vcpkg fails manifest resolution with an unhelpful error when a
manifest names a port its baseline has dropped
([vcpkg #45778](https://github.com/microsoft/vcpkg/issues/45778),
[vcpkg #44640](https://github.com/microsoft/vcpkg/issues/44640)).

Three ways out were considered:

1. **Pin the baseline to an older vcpkg commit** that still has the port. Rejected
   — it would drag every other dependency back to 2023 to solve a problem with
   one of them.
2. **Vendor overlay ports** for `socket-io-client` and `websocketpp` in this
   repository. Viable, and the option to revisit if the source fetch proves
   awkward. It means maintaining two portfiles for libraries vcpkg decided not
   to carry.
3. **Fetch from source at a pinned commit.** Chosen. The upstream repository
   vendors its own `websocketpp`, `asio` and `rapidjson` as submodules, so the
   one pin fixes the whole transport layer: the submodules are fetched at the
   commits its tree records.

### How it is fetched and built

Four source archives, each from GitHub's archive of one commit and each checked
against a SHA-256 in `CMakeLists.txt` before it is extracted, the same way
Catch2's release archive is:

| Archive | Commit | Used as |
|---|---|---|
| socketio/socket.io-client-cpp | `3b7be7e` | added to the build; its `sioclient_tls` target is linked |
| zaphoyd/websocketpp | `56123c8` | headers only |
| chriskohlhoff/asio | `230c0d2` | headers only |
| miloyip/rapidjson | `a36110e` | headers only |

The three below the first are the library's git submodules, at the commits its
tree records for them (read from GitHub's contents API at the pin, and the same
ones listed under "What the pinned commit does with TLS and threads" below). An
archive of a commit leaves submodule directories empty, which is why they are
fetched separately rather than as one recursive clone. The earlier declaration
was a `GIT_REPOSITORY` clone with `GIT_SUBMODULES_RECURSE`; it checked nothing but
the commit SHA of the top repository. Moving the pin means reading the three
submodule commits again from the new tree and replacing all four digests.

GitHub generates these archives on request, so a digest of one assumes GitHub
keeps producing the same bytes for the same commit. Catch2's digest already makes
that assumption. If an archive ever changes, the configure fails on the digest
rather than building something else.

**Only a configure that creates the shared library fetches it.** The Catch2 suite
does not compile the transport, so a configure without vcpkg never downloads the
library and never needs OpenSSL.

What `CMakeLists.txt` does around upstream's own `CMakeLists.txt`, which was
written to be built on its own rather than added to another project:

- **The TLS target is the one linked.** Upstream defines `sioclient` always and
  `sioclient_tls` only when it finds OpenSSL. A configure that ends with no
  `sioclient_tls` stops.
- **`SIO_TLS` reaches the extension through the target.** Upstream defines it
  `PRIVATE`, so no consumer sees it. It is added as an `INTERFACE` definition of
  `sioclient_tls`, so `transport_client.cpp`'s `#error` passes because the TLS
  target is linked and fails if anything else is.
- **`transport_client.cpp` includes `sio_client.h` unconditionally.** It used to
  sit behind `__has_include(<sio_client.h>)` and compiled to an empty object, so
  the transport could vanish from the extension with nothing failing. Now a
  missing header is a compile error, and the configure checks for it before that.
- **The submodule headers go on `sioclient_tls`'s include path by hand**, because
  upstream points at `lib/` directories the archive leaves empty.
- **OpenSSL's headers are `-I`, not `-isystem`, for that target.** CMake treats an
  imported target's include directories as system ones, and AppleClang searches
  `/usr/local/include` before every `-isystem` directory. On an Intel Mac that is
  where Homebrew links its OpenSSL, and on the machine where this was found it was
  OpenSSL 4.1, so asio compiled against 4.1's headers, whose opaque `ASN1_STRING`
  it cannot use, and would otherwise have linked vcpkg's 3.6.4.
- **Upstream's install rules are dropped** by marking its directory
  `EXCLUDE_FROM_ALL`. Without that, `cmake --install` would put its headers, both
  libraries and a CMake package into `include/` and `lib/` of the tree that is
  archived for release. `sioclient`, which nothing links, is excluded from the
  build too.
- **Static.** Upstream's `BUILD_SHARED_LIBS` defaults to `OFF`, and a configure
  that turns it on is refused, because a shared `sioclient_tls` would be one more
  library REAPER cannot find.
- **Upstream's code is compiled with its own warnings**, not this project's, the
  same rule as CEF's wrapper. One warning appears today, an unqualified
  `std::move` in `sio_client_impl.cpp`.
- **On Linux the extension does not export OpenSSL or the client.**
  `--exclude-libs` hides the symbols of `libssl.a`, `libcrypto.a` and
  `libsioclient_tls.a`. Left exported, there are about six hundred `SSL_` and
  `OPENSSL_` functions in the `.so`, and ELF lets the extension's own calls to
  them bind to a system libssl that REAPER or another extension loaded first. The
  macOS build exports them, and is unaffected, because the two-level namespace
  binds those calls inside the image.

### The pin is an untagged `master` commit

CMake pins commit `3b7be7e4173b5bdeed393966e3274f65d513a280` — the tip of
`master` as of 2025-08-28, which is also the last commit upstream has pushed. The
full 40-character SHA, never a branch name and never a tag: a branch pin is not
reproducible and fails the OSSF Scorecard Pinned-Dependencies check. The version
variable reads `3.1.0+3b7be7e (unreleased master)`, because a build that is not
`3.1.0` should not say it is.

**Tag `3.1.0` cannot satisfy requirement 3.1.** The requirement puts the access
token, `clientType`, and `protocolVersion` in the Socket.IO handshake `auth`, and
the server reads `socket.handshake.auth` in `readHandshakeAuth` with no fallback
to the query string or the headers. At `3.1.0` — released 2021-10-12 and still the
newest tag upstream has cut — `sio::client::connect` has three overloads,
`(uri)`, `(uri, query)`, and `(uri, query, http_extra_headers)`, and none of them
takes an auth message. `query` reaches the server as `handshake.query` and
`http_extra_headers` as `handshake.headers`, so neither is somewhere the server
looks; a token in the query string would also be a token in the server's access
log. The overloads taking `const message::ptr& auth` landed six weeks after the
tag, in
[upstream #335](https://github.com/socketio/socket.io-client-cpp/pull/335)
(2021-11-23), and no release has been cut in the years since. Moving the pin past
the newest tag is the only way to reach the overload without forking the library,
and that is the trade taken — forking was the alternative and was rejected.

The overload the extension calls, read from `src/sio_client.h` at the pinned
commit rather than inferred from a changelog:

```cpp
void connect(const std::string& uri, const std::map<std::string,std::string>& query,
             const std::map<std::string,std::string>& http_extra_headers, const message::ptr& auth);
```

### What the pinned commit does with TLS and threads

Read from the source at the pin, not from memory, before anything was built on
it (open question 23 in the design). The commits read are the pin and the
submodule commits it records:

| Repository | Commit |
|---|---|
| socketio/socket.io-client-cpp | `3b7be7e4173b5bdeed393966e3274f65d513a280` |
| zaphoyd/websocketpp (`lib/websocketpp`) | `56123c87598f8b1dd471be83ca841ceae07f95ba` |
| chriskohlhoff/asio (`lib/asio`) | `230c0d2ae035c5ce1292233fcab03cea0d341264` (`version.hpp` says 1.11.0) |
| miloyip/rapidjson (`lib/rapidjson`) | `a36110e11874bcf35af854940e0ce910c19a8b49` |

Paths below are relative to each repository's root.

**TLS: the server's certificate is not verified.**

- `src/internal/sio_client_impl.cpp:628-643`, `client_impl::on_tls_init`, builds
  an `asio::ssl::context(asio::ssl::context::tls)` and sets four options:
  `default_workarounds`, `no_tlsv1`, `no_tlsv1_1`, `single_dh_use`. It sets no
  verify mode, no verify callback, and no trust roots. It is registered as the
  TLS init handler at lines 63-65 when `SIO_TLS` is on.
- asio's `context` constructor, `asio/include/asio/ssl/impl/context.ipp:62-322`,
  calls `SSL_CTX_new(TLS_method())` and sets a TLS 1.0 floor for `tls`
  (lines 275-279), then only `no_compression` (line 321). The per-connection
  engine, `asio/include/asio/ssl/detail/impl/engine.ipp:32-50`, sets only
  `SSL_set_mode` flags. Nothing in asio sets a verify mode or loads trust roots
  unless asked, so the context keeps OpenSSL's default: `SSL_VERIFY_NONE` and an
  empty trust store. The handshake completes whatever certificate the server
  presents.
- websocketpp's TLS socket, `websocketpp/transport/asio/security/tls.hpp`, has
  no verify call anywhere in it. **It does set SNI**: `pre_init`, lines 234-252,
  calls `SSL_set_tlsext_host_name` with the URI's host for every client
  connection when OpenSSL is at least 0.9.8r. Two flaws there: it sends an IP
  literal as SNI (the `TODO` at line 237), and on failure it calls the callback
  twice (lines 246 and 251).
- There is no host name check at any layer. asio at this commit offers
  `asio::ssl::rfc2818_verification` (`asio/include/asio/ssl/rfc2818_verification.hpp:60`)
  and does not have `host_name_verification`, which came later.

So the patch from decision D7 has to set `verify_peer`, install the RFC 2818
host name check, and load trust roots. It does not need to set SNI.

**Threading: `sio::socket::emit` is not safe off the library's io thread, and
the library exposes a way to post onto it.**

`emit` (`src/sio_socket.cpp:600-603`, into `socket::impl::emit` at 268-285 and
`send_packet` at 508-532) does the final WebSocket write on the io thread:
`client_impl::on_encode` hands it over with `io_service::dispatch`
(`src/internal/sio_client_impl.cpp:593-597`), and `send_impl` writes
(324-335). The socket's own state is not protected, though:

- `socket::impl::on_close` (`src/sio_socket.cpp:343-363`) sets `m_client` to
  `NULL` at line 347 without a lock. It runs on the io thread when the server
  sends a disconnect packet (line 401), when a close times out (line 312) and
  when the namespace connect times out (line 505). `emit` tests `m_client` at
  line 270 and dereferences it at 510, 523 and 525, so an `emit` from another
  thread racing a close can dereference null.
- `m_connected` is a plain `bool` (line 178), written on the io thread at 325,
  354 and 375 and read by `send_packet` at 511.
- `on_connected` drains `m_packet_queue` (lines 328-339) while `send_packet`
  checks `m_connected` and then pushes (511-531), so a packet pushed in that
  window stays queued until the next send.
- `s_global_event_id++` (line 275) is unsynchronized. It is reached only for an
  `emit` with an ack, which the extension does not use.

The posting mechanism is `sio::client_options::io_context`
(`src/sio_client.h:22-24`). A client constructed with it calls
`init_asio(io_context)` (`src/internal/sio_client_impl.cpp:50-51`), which
websocketpp records as an external io_service
(`websocketpp/transport/asio/endpoint.hpp:185-197`). The library's own network
thread, started by `connect` (`sio_client_impl.cpp:127`), runs it in
`run_loop` (230-237, through `endpoint::run`, `endpoint.hpp:640-641`). So the
owner of that `io_context` can `asio::post` work that runs on the io thread,
including `emit`. No patch is needed for this. Three things to respect:

- The `io_context` must outlive the `sio::client`.
- Work posted while no run loop is active waits for the next `connect`.
  `run_loop` calls `reset` when the loop ends (`sio_client_impl.cpp:234`,
  `endpoint.hpp:668-670`), so the next run executes it. A posted `emit` should
  hold the `socket::ptr` it was meant for, which is a no-op once that socket has
  closed.
- The library queues an `emit` made while the namespace is not connected and
  replays it on the next connect (`sio_socket.cpp:327-339`, 527-531). Dropping
  envelopes while disconnected (requirement 29.6) has to be decided on the io
  thread, not left to the library.

### The certificate patch

`cmake/patches/socket-io-client-verify-peer.patch` is applied to the fetched
archive by the `PATCH_COMMAND` on its `FetchContent_Declare` (decision D7 in the
monorepo design). It is written against the pinned commit and has to be re-checked
whenever the pin moves. It makes two changes. The certificate change is described
here; the timer change, in `src/sio_socket.cpp`, under "The connection timer" below.
The certificate change touches three files:

- **`src/sio_client.h`** gains two `sio::client_options` fields:
  `load_tls_trust_roots`, called with each new `SSL_CTX`, and
  `tls_certificate_refused`, called with the host and OpenSSL's reason when
  verification fails. `struct ssl_ctx_st` is forward-declared, so the header still
  includes no OpenSSL.
- **`src/internal/sio_client_impl.cpp`**, `on_tls_init`: calls the trust-root hook,
  sets `asio::ssl::verify_peer`, and installs a verify callback that runs
  `asio::ssl::rfc2818_verification` for the host and reports a refusal through the
  second hook. `connect_impl` records the host it parsed from the URL, on the io
  thread, before the connection that calls `on_tls_init` is created.
- **`src/internal/sio_client_impl.h`**: the three members that hold those, and the
  `rfc2818_verification` include.

It fails closed. A trust-root hook that is missing, throws, or adds nothing leaves
an empty store, and `verify_peer` then refuses every certificate. Exceptions from
either hook are caught inside the patch, because both are reached through OpenSSL's
C callbacks.

It does not set SNI (websocketpp's `pre_init` already does) and adds no way to post
onto the io thread (`client_options::io_context` already is one).

**How it is applied, and why not with `patch`.** `cmake/ApplySourcePatch.cmake`
applies the unified diff in CMake alone, run through `cmake -P`. `patch` is on macOS
and Ubuntu but not on a Windows machine unless Git for Windows has put one on the
`PATH`, and `git apply` would need a git the archive fetch otherwise does not. CMake
is on all four CI legs and every contributor's machine. The applier is stricter
than `patch`: each hunk's old text must occur exactly once in the file, at the start
of a line, with no fuzz, and the line counts in each hunk header are checked. A hunk
that does not match stops the configure and names itself, so a moved pin cannot
quietly build a client that does not verify. Every file is checked before any is
written. The first run keeps each original as `<file>.sesh-ai-pristine` beside it,
and every later run starts from that copy, so re-running the step is safe. The
patch's SHA-256 is part of the command, so editing the patch makes FetchContent
apply the new version at the next configure. After population, `CMakeLists.txt`
also checks that `sio_client.h` carries the patch, which catches a
`FETCHCONTENT_SOURCE_DIR_SESH_AI_SOCKET_IO_CLIENT` override that skipped the patch
step.

**The trust roots** come from the operating system, in
`src/transport/platform_trust_roots.cpp`. No CA bundle ships.

| Platform | Source | What it does not cover |
|---|---|---|
| macOS | `SecTrustCopyAnchorCertificates`, the system's built-in anchors | Roots an administrator added to the System keychain or a user added to their login keychain, so a TLS-intercepting proxy is refused |
| Windows | the `ROOT` system store, through `CertOpenSystemStoreW` | Windows adds roots to that store on demand, when something on the machine first needs one. OpenSSL reading the store does not trigger it, so a machine that has never met the server's root can lack it until something else, such as a browser, brings it in |
| Linux | `SSL_CTX_set_default_verify_paths` | It reads `cert.pem` and `certs/` under OPENSSLDIR, which vcpkg's Unix build sets to `/etc/ssl`. Debian and Ubuntu provide the directory, Fedora and Arch the file. `SSL_CERT_FILE` and `SSL_CERT_DIR` override both |

**What a refusal looks like.** The TLS handshake fails, so the WebSocket never
opens and the Socket.IO CONNECT packet carrying the `auth` is never written. The
library calls the fail listener with no error packet before it, the Transport
Client reads the empty code as `network_or_timeout`, and it backs off.
`SocketIoConnection` hands one line from `describe_certificate_refusal` to the
reporter it is constructed with, naming the host and OpenSSL's reason, for example
`Refused the TLS certificate presented by wrong.host.badssl.com: certificate does
not match the host name.` The reporter is called on the io thread.

Checked on macOS (`x64-osx`) with a throwaway program linked against the patched
`libsioclient_tls.a`, connecting with no `auth` at all: `expired.badssl.com`,
`wrong.host.badssl.com`, `self-signed.badssl.com` and `untrusted-root.badssl.com`
were refused with the reasons OpenSSL gives for each. `badssl.com` passed TLS and
failed at the WebSocket upgrade, as a site that is not a Socket.IO server should.
`sesh-ai.app` passed TLS and answered with the server's own `CONNECT_ERROR`, and
with the trust-root hook adding nothing it was refused with "unable to get local
issuer certificate". The Windows and Linux branches are compiled by CI and have not
been run against a live server.

### The connection timer

The same patch file carries a second change, to `src/sio_socket.cpp`, because a
namespace socket's timer could outlive the connection it was for. At the pin:

- `socket::impl::send_connect` (lines 287-296) starts a 20 second
  `m_connection_timer` when it sends the CONNECT packet carrying the `auth`. Only
  `on_connected` (316-322), on the server's CONNECT answer, and `on_close` cancel it.
  A CONNECT_ERROR reaches `on_socketio_error` (490-493), which calls the error
  listener and leaves the timer running.
- `socket::impl::close` (298-314) on a connected socket sends DISCONNECT and reuses
  the same member as a 3 second timer that calls `on_close`. Only the server's
  DISCONNECT ends that wait early.
- `socket::impl::on_disconnect` (370-381), which the client calls on every socket
  when the transport closes or fails, cancels neither.

A pending timer keeps the library's io loop running after the transport has closed,
and `client_impl::connect` joins that loop's thread when the client is closing or
closed (`src/internal/sio_client_impl.cpp:90-104`). So after a refused handshake,
the Transport Client's retry (requirement 3.6) blocked the Network Worker until
about 20 seconds after the refused CONNECT, and closing a connected socket held the
next connect, and the destructor's `sync_close`, for 3 seconds.

The patch adds two hunks:

- **`on_socketio_error`** cancels and drops the CONNECT timer when the socket is not
  connected, because a CONNECT_ERROR is the server's answer to the CONNECT, as a
  CONNECT is in `on_connected`.
- **`on_disconnect`** cancels and drops whichever timer is pending. With the
  transport gone, no CONNECT answer can arrive and no DISCONNECT is worth waiting
  for. The close timer's handler is bound without the error code, so cancelling it
  runs `on_close` straight away, which is what its expiry would have done 3 seconds
  later. The CONNECT timer's handler, `timeout_connection`, returns on the error.

A socket whose CONNECT gets no answer at all, with the transport still open, still
times out after 20 seconds as upstream intends. The timer has no other users.

It is in the same file rather than a second patch because the applier keeps one
pristine copy per file and one command per fetch, and a single patch keeps one
digest, one atomic check of every hunk before any file is written, and one thing to
re-check when the pin moves. The file name still says what the first change does.

What the extension does on top of this, for requirement 17.6: after
`expired_token`, `SocketIoConnection::open` is usually called while the old
transport is still open, and the library's `connect` does nothing then. `open` posts
the close to the io thread, waits for it to run, and then calls `connect`, which
joins the closing loop and starts the new attempt
(`src/transport/socket_io_attempt_start.h`). It cannot close and connect from the
io thread, because `connect` would join that thread from itself.

### The supply-chain position

Stated plainly, because it is accepted rather than overlooked:

- Upstream's last commit is 2025-08-28 and its last release is 2021-10-12. The
  repository is MIT licensed and not archived, but it is close to dormant.
- `websocketpp`, vendored as a submodule and pinned at `56123c8` — the 0.8.2
  release merge of 2020-04-19 — has had no functional development since April
  2020. Its only 2025 commits were a `cmake_minimum_required` bump for CMake 4
  compatibility. It is the transport layer under every byte the extension sends.
- Both `socket-io-client` and `websocketpp` were removed from the vcpkg registry,
  which is why this section exists at all.

The cost: a defect or vulnerability in the WebSocket or TLS handling will
probably not be fixed upstream, so it gets fixed or routed around here. The
buy: one pinned unit that vendors its own `websocketpp`, `asio`, and `rapidjson`,
needs no Boost, and compiles with C++11.

### Dependabot cannot watch this dependency

Dependabot has supported vcpkg manifests since
[August 2025](https://github.blog/changelog/2025-08-12-dependabot-version-updates-now-support-vcpkg/),
so it can watch the four ports in `vcpkg.json`. It cannot watch this one. There
is no CMake `FetchContent` support —
[dependabot-core #7451](https://github.com/dependabot/dependabot-core/issues/7451)
is open — and the umbrella "add support for C++ projects" request,
[#2027](https://github.com/dependabot/dependabot-core/issues/2027), was closed on
2026-01-31 on the grounds that vcpkg now exists and CMake and Conan are tracked
separately. A `FetchContent` commit pin is therefore invisible to it, as are the
CEF distribution and the REAPER SDK, for the same reason.

Monitoring this pin has to be something else: a scheduled CI job that compares
the pinned SHA against upstream `master` and the tag list and opens an issue when
either moves. **Follow-up, not built here** — task 21.1's CI workflow is where it
belongs.

The decision and the alternatives that were turned down are recorded as ADR 0021
in the monorepo.

### Deferred alternative: `jfayot/sioxx`

[`jfayot/sioxx`](https://github.com/jfayot/sioxx) — a C++17 Socket.IO client on
Boost.Asio, Boost.Beast, and nlohmann/json, with namespace auth in a tagged
release — was evaluated and deferred, because it needs Boost 1.74+, OpenSSL, and
CMake 3.28, sits on a v0.x line with a single maintainer (v0.3.0 at the time of
writing), and its long-polling fallback would have to be disabled for requirement
3.1. The swap surface is one translation unit behind the `SocketConnection` seam,
so whoever meets the `websocketpp` problem next can take this up without
disturbing the rest of the transport.

## OpenSSL

The TLS stack under the Socket.IO client: asio's SSL support is written against
OpenSSL. Pinned in `vcpkg.json` at 3.6.4, port version 1, the version the
`builtin-baseline` resolves to, with an override beside the other three. It is a
top-level manifest dependency, like the JSON libraries, and only
`sesh_ai_extension` links it; a configure without vcpkg builds the Catch2 suite
with no OpenSSL at all. A manifest feature for it was considered and not used:
the JSON libraries are also needed by the library alone and are not behind one,
and the suite's independence from OpenSSL already comes from the configure
without vcpkg.

**Linked statically, on every platform.** On Windows a shared OpenSSL is
`libssl-3-x64.dll` and `libcrypto-3-x64.dll`, imported by the extension, and an
imported DLL is resolved through the host's search path. The host is REAPER, so
the loader looks beside `reaper.exe`, finds nothing, and refuses to load the
extension, the problem task 32.2 solved for `libcef.dll` by delay-loading it.
Delay-loading OpenSSL would also work, and was rejected: CEF is delay-loaded
because it is a large runtime that has to sit beside the binary anyway, while
OpenSSL linked in is two fewer DLLs to place, sign and find. On Linux a shared
OpenSSL would mean whichever `libssl.so.3` the producer's distribution has, at
whatever version that is.

- **macOS and Linux:** vcpkg's default triplets (`x64-osx`, `arm64-osx`,
  `x64-linux`) are static already.
- **Windows:** linkage is a property of the vcpkg triplet, so `CMakeLists.txt`
  chooses `x64-windows-static-md` (`arm64-windows-static-md` on an Arm host) before
  `project()` when no triplet is named. The release workflow already named that
  triplet; CI now gets it too, so CI builds what ships.
- **Checked, not assumed.** Where the library is created, a configure whose OpenSSL
  is shared stops: on Windows, a `libssl*.dll` or `libcrypto*.dll` in the `bin/`
  beside the `include/` that was found; elsewhere, a library that is not a `.a`.
  `OPENSSL_USE_STATIC_LIBS` is also set, which asks a system OpenSSL for static
  libraries and makes vcpkg's wrapper warn about a DLL build.

**The platform floors reach both.** OpenSSL is the first port here that vcpkg
builds with something other than CMake (OpenSSL's own Perl `Configure` and
`make`), which is the case `MACOSX_DEPLOYMENT_TARGET` in `CMakeLists.txt` was
chosen to cover. On the `x64-osx` build where this was added, every object in
`libssl.a` and `libcrypto.a`, the four objects of `libsioclient_tls.a`, and the
extension itself read `minos 13.0` with `otool -l`. The Socket.IO client needs
nothing extra for macOS: it is a subdirectory of this build and inherits
`CMAKE_OSX_DEPLOYMENT_TARGET`. On Windows asio reads `_WIN32_WINNT`, which
`sesh_ai_platform_floor` cannot give it (an interface library outside upstream's
export set fails generation), so `sioclient_tls` gets
`_WIN32_WINNT=${SESH_AI_WINDOWS_NT_FLOOR}` directly. glibc is a property of the
linking machine, as for everything else. The binary-cache caveat in
`CMakeLists.txt` applies: the deployment target is not in vcpkg's ABI hash.

OpenSSL 3 is Apache-2.0. Its notice is the `copyright` file vcpkg installs, which
is OpenSSL's `LICENSE.txt`. The OpenSSL 3.6.4 source tree has no `NOTICE` file, so
there is nothing further for Apache-2.0 section 4(d) to reproduce.

## REAPER extension SDK

The plugin boundary itself: `reaper_plugin.h` for the registration table REAPER
hands the extension at load, and `reaper_plugin_functions.h` for the C API the
tool implementations call. Cockos distributes it freely as a header-only
mini-SDK, published at
[justinfrankel/reaper-sdk](https://github.com/justinfrankel/reaper-sdk), so it is
located rather than resolved from a registry.

It takes two repositories, because the headers need each other. On macOS and
Linux `reaper_plugin.h` includes `"../WDL/swell/swell.h"` — a path relative to
its own location — so a usable tree is the merged layout the SDK's own README
describes:

```
<root>/sdk/     from justinfrankel/reaper-sdk
<root>/WDL/     the inner WDL directory of justinfrankel/WDL
```

On Windows `reaper_plugin.h` reaches for `<windows.h>` instead and WDL is not
needed, but the acquisition produces the same tree on all three platforms so a
developer moving between them does not meet a different layout.

Search order:

1. `-DSESH_AI_REAPER_SDK_ROOT=<path>`
2. the `REAPER_SDK_ROOT` environment variable
3. `third_party/reaper-sdk` in this repository

A directory counts when both headers are present, plus swell on the platforms
that need it — checking the headers rather than the directory means a
half-finished clone reports as missing instead of failing later in a compile.

To clone the pinned commits into `third_party/reaper-sdk` (ignored by git):

```sh
cmake -S . -B build -DSESH_AI_DOWNLOAD_REAPER_SDK=ON
```

Both commits are pinned in `CMakeLists.txt`. Git history is stripped after the
clone, because what is wanted is a pinned header tree rather than a checkout to
develop in; the result is about 13 MB, essentially all of it WDL. Nothing large
is committed — `third_party/` is ignored and the SDK arrives at configure time or
not at all. The download is opt-in even though it is cheap, because a build that
reaches the network without being asked is a worse default than one that explains
what it is missing. CI passes `-DSESH_AI_REQUIRE_REAPER_SDK=ON`.

**On macOS and Linux the build also needs Perl.** The panel's dialog resource,
`src/entry/panel_window.rc`, is compiled directly on Windows. Elsewhere WDL's
`swell/swell_resgen.pl` turns it into C++ at build time, and the library compiles
WDL's SWELL module stub with `SWELL_PROVIDED_BY_APP` so the dialog is created
through the SWELL functions REAPER provides. macOS ships `/usr/bin/perl`, Ubuntu
ships `perl-base`, and all four CI runner images have Perl, so nothing installs
it. WDL also includes a PHP version of the generator, which is not used because
PHP is missing from the `macos-15` and `ubuntu-22.04` images. The "panel's dialog
resource, and SWELL" section of `CMakeLists.txt` has the detail.

**No header outside a `*_reaper_*.cpp` includes the SDK.** Each component that
needs REAPER declares the narrowest interface it needs — `TimerRegistrar` is two
methods — implements it in one translation unit that includes the SDK, and the
suite substitutes a fake. There is no single `ReaperApi` interface enumerating
everything REAPER can do.

That is enforced structurally rather than by convention: the SDK include path is
added to the shared library target only, never to `sesh_ai_tests`, so a header
that reaches the SDK cannot be included from a test and the build says so. It is
also marked `SYSTEM`, because the SDK's inline virtuals produce about sixty-five
`-Wall -Wextra` warnings per translation unit, and warnings nobody can fix train
people to ignore warnings.

## CEF

CEF is a per-platform binary distribution measured in hundreds of megabytes, not
a package in a registry, so CMake locates it rather than resolving it. Search
order:

1. `-DSESH_AI_CEF_ROOT=<path>`
2. the `CEF_ROOT` environment variable
3. `third_party/cef/cef_binary_<version>_<platform>_minimal` in this repository

A directory counts as a distribution when it contains `cmake/FindCEF.cmake`, the
module CEF ships for embedders. Once found, `find_package(CEF)` runs and the
wrapper in `libcef_dll/` is compiled from source with the same settings as the
code consuming it.

The shared library is always built against CEF. When none of the three places
holds a distribution, configuration downloads the pinned one into
`third_party/cef` (ignored by git), so a plain configure with vcpkg is enough:

```sh
cmake -S . -B build
```

The download happens only in a configure that is about to create the library,
once every other prerequisite above is present. A configure without vcpkg, which
builds only the Catch2 suite, never downloads CEF and never configures it, even
when a distribution is already on disk. `-DSESH_AI_DOWNLOAD_CEF=OFF` forbids the
download, and then one of the three places above has to hold a distribution
already.

The archive is verified against the SHA1 published in the
[CEF build index](https://cef-builds.spotifycdn.com/index.json) before it is
extracted. Those digests live in `CMakeLists.txt`, one per platform; bumping
`SESH_AI_CEF_VERSION` means replacing them from the index.

To do it by hand instead, download the `minimal` archive for your platform from
[the CEF builds page](https://cef-builds.spotifycdn.com/index.html), extract it,
and point `-DSESH_AI_CEF_ROOT` at the result.

CEF is required for the extension. When the library would be created and no
distribution can be located, downloaded or extracted, configuration stops with a
message saying how to supply one. There is no option to build the library
without it, because an extension built that way would load in REAPER and never
be able to show its panel. The Catch2 suite is the one target that needs neither
CEF nor vcpkg; see "Catch2" below.

CEF is BSD-licensed, in the distribution's `LICENSE.txt`, and the Chromium
binaries it wraps carry their own notices in `CREDITS.html`. Both ship, in
`sesh_ai_licenses/cef/`; see "What ships, and its notices" below.

### Locales

The distribution carries 55 Chromium locales. The release ships eight, which
cover the seven the chat panel speaks plus Chromium's own fallback: `en-US`,
`de`, `ja`, `pt-BR`, `es`, `es-419`, `fr` and `it`. `en-US` is required
because Chromium falls back to it and loads no locale at all without it, and
`es-419` is there because Chromium resolves Latin American Spanish to it rather
than to `es`. On Windows and Linux they are `locales/<name>.pak`; on macOS they
are `<name>.lproj` directories inside the framework, trimmed before it is
signed. The mapping and the Chromium sources it was checked against are in
`SESH_AI_CEF_KEPT_LOCALES` in `CMakeLists.txt`. Bumping the CEF pin means
checking those names again; a name the distribution lacks stops the build.

### No process sandbox

The extension runs CEF with `no_sandbox` on every platform. Chromium's sandbox
assumes it owns the host process and its bundle or install directory, and inside
REAPER it owns neither: on macOS a sandboxed helper may only read REAPER.app and
cannot load the framework from `UserPlugins`, on Windows the sandbox has to be
set up in REAPER's own entry point, and on Linux it needs a root-owned setuid
`chrome-sandbox` beside REAPER's executable. `process_sandbox_enabled` in
`src/ui/ui_host.h` has the details.

The build follows from that. On macOS and Linux `CMakeLists.txt` sets CEF's
`USE_SANDBOX` option off before `find_package(CEF)`, and stops if it is on,
because the helper would otherwise enter the sandbox before loading the
framework. Passing `-DUSE_SANDBOX=ON` there has no effect. Windows keeps CEF's
default, which there links no sandbox library and only selects the API version.
CEF's Linux `chrome-sandbox` is not copied beside the binary and does not ship.
The macOS framework still carries `Libraries/libcef_sandbox.dylib`, as CEF
distributes it; nothing loads it.

## What ships, and its notices

`cmake --install build --prefix <dir>` produces the tree a producer unpacks into
REAPER's `UserPlugins`, and the release workflow archives exactly that. The
notices travel in `sesh_ai_licenses/`, never loose beside the binary:
`UserPlugins` is shared by every extension installed, and `LICENSE` or
`CREDITS.html` from another extension would overwrite ours, or ours theirs.

| File | Covers | Why it ships |
|---|---|---|
| `sesh_ai_licenses/LICENSE` | this repository | MIT; the notice accompanies copies |
| `sesh_ai_licenses/cef/LICENSE.txt` | CEF, including `libcef_dll_wrapper` | BSD-3; the wrapper is statically linked into the extension and the helpers, and the CEF binaries ship |
| `sesh_ai_licenses/cef/CREDITS.html` | Chromium and its third-party code | inside the CEF binaries that ship |
| `sesh_ai_licenses/nlohmann-json/copyright` | nlohmann/json | MIT; compiled into the extension |
| `sesh_ai_licenses/json-schema-validator/copyright` | nlohmann/json-schema-validator | MIT; statically linked into the extension |
| `sesh_ai_licenses/openssl/copyright` | OpenSSL | Apache-2.0; statically linked into the extension |
| `sesh_ai_licenses/socket.io-client-cpp/LICENSE` | socket.io-client-cpp | MIT; statically linked into the extension |
| `sesh_ai_licenses/websocketpp/COPYING` | websocketpp, and the base64, SHA-1, MD5 and UTF-8 validation code it carries | BSD-3 and those notices; compiled into the Socket.IO client |
| `sesh_ai_licenses/asio/LICENSE_1_0.txt`, `sesh_ai_licenses/asio/COPYING` | asio | BSL-1.0, which asks for nothing in object code; shipped anyway so every linked library is listed |
| `sesh_ai_licenses/rapidjson/license.txt` | rapidjson | MIT; compiled into the Socket.IO client |
| `sesh_ai_licenses/ui/third-party-licenses.md` | the npm packages in the chat panel's bundle: React, i18next, react-markdown and what they pull in; and the Inter and IBM Plex Mono fonts, from `@fontsource/inter` and `@fontsource/ibm-plex-mono` | MIT and ISC for the code, compiled into the minified script, which keeps none of their notices; SIL OFL 1.1 for the fonts, whose woff2 files ship in `sesh_ai_ui/assets/` and which the OFL requires to travel with its copyright notice and licence |

The Socket.IO client's four notices are read from the fetched archives, so each
is the text at the commit linked.

The three vcpkg notices are the `copyright` files vcpkg installs per port under
`vcpkg_installed/<triplet>/share/<port>/`, installed as they are rather than
restated, so they are always the text of the version linked. An install
configured without vcpkg has no such files and stops rather than shipping the
binary without them.

The UI's notices are written by `npm run build`, through Vite's `build.license`
option, to `ui/dist/third-party-licenses.md`: each package's name, version,
SPDX identifier and the text of its `LICENSE`. Vite lists the packages Rollup
put in the bundle, so the dev dependencies (Vite, Vitest, ESLint, TypeScript)
and what tree-shaking removed are not in it; that is 60 packages today, out of
96 non-dev entries in `ui/package-lock.json`. The rest are type-only packages
and modules no bundled code reaches, such as `debug`, which `micromark` imports
only in its development build.

The two font packages are listed the same way. `ui/src/styles/fonts.ts` imports
their per-subset `@font-face` stylesheets (Inter 400, 500 and 600; IBM Plex Mono
400 and 500; each in `latin` and `latin-ext`), so the stylesheets are modules in
the bundle and Vite credits the packages, with the OFL text from each package's
`LICENSE`. The woff2 files they reference are emitted into `ui/dist/assets/` and
load from there; nothing is fetched from a font service.
`ui/src/build-output.test.ts` checks that, and that both OFL texts are in the
notices file.

The waveform symbol in the panel's header, `ui/src/assets/sesh-ai-waveform.svg`,
is the project's own mark, an unmodified copy of `branding/sesh-ai-waveform.svg`
in the Sesh AI monorepo, which holds the master. The build inlines it into the
script. It is not a third-party asset and needs no notice.

The install puts `third-party-licenses.md` in
`sesh_ai_licenses/ui/` and leaves it out of `sesh_ai_ui/`, and a `ui/dist`
without it stops the install, as a missing `index.html` does.

Vite reads only `LICENSE`, `LICENCE` and `COPYING`. Apache-2.0 also requires a
package's `NOTICE` file to be reproduced, and Vite never reads one. No bundled
package is Apache-2.0 or ships a `NOTICE` today; the lockfile's Apache-2.0
packages are TypeScript and dependencies of ESLint, Vitest, jsdom and Testing
Library, none of them bundled. A
check in `ui/vite.config.ts` fails the UI build when a bundled package ships a
`NOTICE` file, or has no licence file and would be listed with only its
identifier, so a dependency change that adds either has to reproduce it before
the build passes.

Linked in, and needing no notice of its own:

- **WDL's SWELL module stub** (`swell-modstub.mm` on macOS,
  `swell-modstub-generic.cpp` on Linux) and the **REAPER SDK headers** are under
  Cockos's zlib-style licence, which asks for nothing in a binary distribution.

Not in what ships:

- **Catch2** links only into `sesh_ai_tests`, which is not installed.
- **socket.io-client-cpp's headers, libraries and CMake package.** Its install
  rules are dropped; see "How it is fetched and built".
- **`SECURITY.md` and this file.** Both are about the repository, not the
  installed extension, and both would be more generic names in a shared
  directory.
- **The Windows import library** of the extension, and CEF's `libcef.lib`.
  Both are link-time only.
- **The Vite source map**, which only a developer with `ui/` in front of them
  has a use for.

## Catch2

Preferred from vcpkg. When no toolchain provides it, CMake fetches release
`v3.16.0` from source and verifies the archive against its SHA256. Turn that off
with `-DSESH_AI_FETCH_CATCH2=OFF`, in which case the test target is not created
and configuration says so.

Build and run the suite:

```sh
cmake -S . -B build
cmake --build build --target sesh_ai_tests
ctest --test-dir build --output-on-failure
```

Each Catch2 test case is registered with ctest individually, so a failure names
the case rather than the binary.

The suite does not link the shared library and has neither the REAPER SDK nor CEF
on its include path. That is deliberate — see the SDK section above.

## CI configuration

The two `REQUIRE` options exist so that everything configuration is willing to
skip on a developer machine is a failure in CI. CEF needs no option: its download
is on by default, and a library that cannot get it already stops configuration.
Every leg of both workflows configures this way, so every leg builds against
CEF. `ci.yml` exports `VCPKG_ROOT` instead of passing `-DSESH_AI_VCPKG_ROOT`,
for the Windows path reason its comment gives, and `release.yml` adds the vcpkg
triplet and, on macOS, the architecture.

```sh
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DSESH_AI_VCPKG_ROOT=/path/to/vcpkg \
  -DSESH_AI_DOWNLOAD_REAPER_SDK=ON -DSESH_AI_REQUIRE_REAPER_SDK=ON \
  -DSESH_AI_REQUIRE_EXTENSION_LIBRARY=ON
```

### MSVC 14.52 miscompiles the inlined string-bounding helpers

The Windows leg is not pinned to a toolset, and `windows-2025` moved to MSVC
14.52.37025 (cl 19.52.37032). At /O2 that compiler miscompiles the small helpers
that bound a string to a schema `maxLength` and return it by value, once they are
inlined into an aggregate, constructor, or `std::variant` initialiser. Callers get a
string whose small-string buffer holds garbage: error codes read as control
characters and described results lose their names.

It is the optimizer, not one spelling of the helpers. The same sources pass in a
14.52 Debug build, under clang-cl with the 14.52 STL, under 14.51, and on GCC and
Apple Clang. With the helpers written as a named `std::string`, `resize`, and
return, 12 of 1,124 tests failed; rewriting them to build the string from
`std::string_view::substr` moved the bug rather than removing it, and 144 failed.

So the bodies stay as they were and the compiler is kept away from them instead.
`src/compiler_workarounds.h` defines `SESH_AI_MSVC_NOINLINE` (`__declspec(noinline)`)
and a `SESH_AI_MSVC_OPTIMIZATION_OFF`/`_ON` pair (`#pragma optimize("", off)` and
`on`), all three empty unless the compiler is cl 19.52 or later and not clang-cl.
Every helper of this shape carries both: `detail::within_schema_bounds` in
`src/daw/tool_executor.h`, `detail::bounded_fx_string` and
`detail::bounded_optional_fx_string` in `src/daw/tools/fx_tools.h`,
`detail::bounded_item_string` in `src/daw/tools/item_tools.h`,
`marker_region_detail::within_name_bounds` in `src/daw/tools/marker_region_tools.h`,
`detail::bounded_track_state_string` in `src/daw/tools/track_state_tools.h`,
`compose_agent_undo_description` and `normalise_undo_entry_description` in
`src/daw/undo_manager.h`, `truncate_to_length` in `src/transport/schema_validator.h`,
and `within_written_bounds` in `src/transport/tool_payload_writing.h`. The helpers
are a copy and a length check each, so an unoptimised, uninlined call costs nothing
measurable, and callers are compiled as before.

Remove the header and its uses once a fixed MSVC release is out and the Windows CI
leg passes on it with the macros defined empty. The CI compiler stays unpinned on
purpose, so a later toolset is tested as it arrives.

## Supported platforms

| Platform | Floor | Set by |
|---|---|---|
| macOS, arm64 and x86_64 | **13.0 Ventura** | `CMAKE_OSX_DEPLOYMENT_TARGET` in `CMakeLists.txt` |
| Windows, x64 | **Windows 10 22H2** | `_WIN32_WINNT=0x0A00` on the library target |
| Linux, x64 | **glibc 2.35** — Ubuntu 22.04 LTS, Debian 12 | the image the Linux build leg links on |

Declared in the build system rather than inherited from a CI runner image, which
is the whole point of having them written down. With nothing set, the binary's
compatibility is whatever the build machine's SDK or glibc happened to be, so the
floor silently tracks GitHub's image rollout — and those move: `ubuntu-latest`
migrates from Ubuntu 24.04 to 26.04 between 19 October and 19 November 2026. Every
runner label in `.github/workflows/` is pinned for that reason.

**macOS 13 is set by CEF, not chosen.** The pinned distribution is Chromium 154,
and Chromium 151 dropped macOS 12 Monterey, so Ventura is the oldest CEF permits.
Going lower would mean four Chromium milestones back and six re-derived digests.

**glibc has no flag.** A shared object requires whatever version the machine that
linked it provided, so the only way to promise 2.35 is to link on 2.35 — which is
why the Linux legs build on `ubuntu-22.04` rather than on a newer image.

`scripts/check-cef-platform-floor.sh` is what keeps these honest. It runs on the
macOS and Linux legs in both workflows, reads CEF's own minimum off the
downloaded distribution — `minos` from the framework's `LC_BUILD_VERSION`, and the
highest versioned glibc symbol in `libcef.so` — and fails the build when either
exceeds the floor above. CEF sets the real minimum on both platforms, and without
the check a mismatch produces a library that compiles, links, and then fails to
load on exactly the machines the floor existed for.

### Windows producers need the Visual C++ redistributable

Windows builds use the `x64-windows-static-md` triplet: vcpkg's static libraries
against the **dynamic** CRT. The release workflow names it, and `CMakeLists.txt`
chooses it when no triplet is named, which is how CI gets it (see "OpenSSL"). So
`json-schema-validator` and OpenSSL are linked in rather than shipped as DLLs,
and CEF is forced to `/MD` so one CRT
is in play throughout — but the CRT itself is not in the archive.

That makes the Microsoft Visual C++ Redistributable for Visual Studio 2015–2022
(x64) an install-time requirement, independent of the Windows version floor. Most
machines running REAPER already have it, since REAPER's own installer and most
plugins need it. It is documented here rather than solved with a build flag:
`x64-windows-static` would avoid it and give two CRTs in one process, which is a
worse problem than a prerequisite.

Unverified, like everything else about the Windows leg — no Windows machine here
has configured this build.
