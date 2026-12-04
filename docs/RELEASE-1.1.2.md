# Spiral OS 1.1.2

Security and correctness follow-up to 1.1.1.

## Fixes

- Form focus is cleared whenever the document changes: local loads,
  navigation/reload, new tabs and tab close. Previously a focused form field
  from the old page could be dereferenced against a freed document arena after
  a reload or tab change.
- Cookie `Domain=` now rejects single-label TLDs (`com`, `io`, ...) and common
  multi-label public suffixes (`co.uk`, `com.au`, `github.io`, ...) in addition
  to requiring the request host or a parent domain, so one site cannot plant
  cookies for an entire registry.
- Find no longer appends a duplicate "match N of M" to the status line, and
  navigation resets the match count instead of showing the previous page's.
- `F5` only reloads when a Browser object exists; otherwise it falls back to
  opening Files instead of dereferencing NULL.
- Browser self-tests add stale-focus, public-suffix cookie and active-tab
  download regressions.

## Tests

`make test` on spiral-vm (KVM): `SELFTEST: PASS 80/80`. `make` links the
release kernel. HTTPS is still verified by host-harness live fetches and
in-kernel vectors, not from inside the guest (no NIC in the test VM), and
JavaScript is still not implemented.
