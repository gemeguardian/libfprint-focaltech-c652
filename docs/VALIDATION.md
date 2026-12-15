# Driver hardening validation

The template representation, six-inlier matching threshold, enrollment policy,
persistent learning and reset recovery are unchanged. USB handling preserves
both descriptor-detected endpoint layouts and padded replies introduced in
version 0.1.2. See [security notes](SECURITY.md) for lifecycle limitations.

```sh
meson setup build
meson compile -C build
meson test -C build --print-errorlogs
make
```

The seven suites check capture framing/cancellation, recovery before a new scan
on the same link, bounded drains and failed-open cleanup, transactional gallery
parsing, retained learning with corrupt-update rejection, private atomic output,
end-to-end synthetic gallery exports, evaluator/driver parity and exact shared
preparation parity. They run without a reader or root; no fingerprint images
or templates are distributed.

The combined quality/extraction path previously produced identical decisions,
keypoints and descriptors on 200 local captures, saving approximately 2–3 ms
per input with one OpenCV thread. This is not a full-login benchmark.

An earlier local no-reset experiment combined with a runtime-power override
observed 17/20 first-touch matches on one reader. That experimental lifecycle
is not the reset-preserving implementation here and does not validate its
recognition or suspend/resume behavior. Hardware validation of this revision
remains outstanding; no recognition or security improvement is claimed.
