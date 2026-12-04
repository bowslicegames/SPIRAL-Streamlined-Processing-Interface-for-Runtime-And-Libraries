# Spiral OS 1.1.1

A correctness release for the 1.1 browser. It supersedes the 1.1.0 ISO, which
was built from the original browser commit before these fixes.

**Superseded by 1.1.2**, which clears stale form focus and rejects
public-suffix cookie domains.

## Fixes

- Find cycles through every **occurrence**, not one per text node, and the
  exact word is outlined at its real fragment position.
- `Ctrl+F`, `Ctrl+T`, `Ctrl+W` and `Ctrl+R` work on both the PS/2 and USB HID
  keyboards; `F5` reloads when the Browser is focused.
- Cookie `Domain=` is accepted only for the request host or a parent domain,
  and `Path=` uses RFC 6265 boundary matching (`/foo` does not match
  `/foobar`).
- Downloads save the active tab's own document, not the last fetch performed
  by any tab.
- The real TLS protocol/cipher name is shown instead of a placeholder.
- The Browser's download list is reachable from the `DL` toolbar button.
- The cosmetic stop button and unreachable `browser_stop`, `browser_busy` and
  `browser_find_text` APIs were removed.
- Browser self-tests now cover find cycling, cookie domain/path rules and HTTP
  header extraction (in addition to chunked and gzip decoding).

## Tests

`make test` on spiral-vm (KVM): `SELFTEST: PASS 80/80`. `make` links the
release kernel. As before, no network adapter exists in the test VM, so HTTPS
is proven by host-harness live fetches and in-kernel vectors, not by an
end-to-end guest request; JavaScript is still not implemented.
