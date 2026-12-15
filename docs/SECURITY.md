# Driver hardening

The driver remains an experimental biometric convenience mechanism. Small
wrong-finger samples do not establish a population false-accept rate or spoof
resistance. The template format, threshold and persistent learning behavior
are unchanged.

## USB lifecycle and cancellation

The existing reset on open is retained for recovery after suspend/resume or a
crashed daemon. Endpoint addresses are detected from USB descriptors, and
padded frames remain accepted with their checksum verified at the declared
position. Opening drains at most 32 KiB within 250 ms, with each read limited
to 100 ms or the remaining budget. Quiet timeouts succeed; transport errors,
cancellation and exhausted limits fail and release the claimed interface.

Synchronous GUsb transfers do not implement cancellation themselves, so the
driver checks it before and after bounded transfers. An interrupted request
marks its link dirty. Before the next scan sends a command on the same claimed
device, the remaining reply is drained with the new scan's cancellable and the
same byte/time limits. A failed drain prevents the next command. Cancellation
is observed when the current transfer returns (read timeout: two seconds).

## Galleries and diagnostic exports

Gallery decoding is transactional. Empty/oversized counts, truncation and
nested/outer trailing bytes are rejected without importing a partial gallery.
This includes learned side files: a damaged update cannot partially append to
the base gallery. Persistent learning, its confidence margin and FIFO limit
remain unchanged. Its deletion lifecycle needs separate discussion; this
hardening change does not claim that deleting an enrollment erases side files.

Diagnostic exports use a same-directory temporary inode with mode `0600`,
renamed into place without following an existing destination symlink.
Capture/gallery directories use `0700` and must belong to the effective user;
directory symlinks are refused. Capture labels cannot traverse paths. Use the
udev access rule and run capture unprivileged from a private working directory;
sudo capture into user-owned directories is unsupported. Shell-redirected CSV
still requires `umask 077`.

## Validation

The seven Meson suites use synthetic inputs and mocked USB without a reader or
root access. They cover both endpoint layouts and padded frames, cancellation
and a subsequent scan on the same link, bounded drain/error cleanup, reset
failure, transactional parsing, retained learning, atomic private exports,
evaluator semantics and exact preprocessing parity.

```sh
meson setup build
meson compile -C build
meson test -C build --print-errorlogs
make
```

Installing a build is separate from running these checks. These tests do not
modify system authentication, enrollment or the installed driver. Hardware
suspend/resume and cross-session recognition still require live validation.
