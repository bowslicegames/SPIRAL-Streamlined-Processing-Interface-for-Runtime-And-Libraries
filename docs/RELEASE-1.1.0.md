# Spiral OS 1.1.0

This release adds a graphical browser engine with HTTPS, a TLS stack, image
decoders and window resizing.

**Superseded by 1.1.1.** The 1.1.0 ISO was published before the browser
cookie, find, shortcut and download fixes landed; use 1.1.1. It is cut from the `main` branch after the
self-test suite passed; the ISO is built by the release workflow.

## Browser engine

- `kernel/dom.c` parses HTML into a real tree: implied and self-closing tags,
  entity decoding, raw-text elements, depth/arena limits.
- `kernel/css.c` parses stylesheets (including the user-agent sheet), matches
  type/class/id/attribute selectors with descendant and child combinators,
  cascades by importance, specificity and source order, resolves em/percent
  lengths, inherits text properties and applies `@media` width queries.
- `kernel/layout.c` builds and paints the box tree: block and inline flow with
  word wrapping, inline-block, flex rows/columns, a basic grid, tables, form
  controls, images, borders/margins/padding, `position` offsets, list markers,
  hit-testing, find, and reflow for viewport changes and 100/200/300 % zoom.
- `kernel/url.c` parses and resolves absolute, relative, query and fragment
  references.
- `kernel/image.c` decodes PNG (all filters, bit depths, palette, tRNS), GIF
  (including interlaced), BMP and baseline JPEG, and inflates zlib/gzip for
  `Content-Encoding`.
- `kernel/browser.c` provides three tabs, 64 history entries, 32 bookmarks, an
  in-memory cookie jar, redirects (up to five), same-origin stylesheets and
  images, GET form submission, find, downloads, zoom and persisted state.

## HTTPS and TLS

- `kernel/tls.c` is a TLS 1.3 client (X25519/P-256 ECDHE, AES-128/256-GCM,
  ChaCha20-Poly1305, RFC 8448 key schedule) with a TLS 1.2 ECDHE fallback,
  SNI and `http/1.1` ALPN.
- `kernel/x509.c` validates RSA, P-256 and P-384 certificate chains and
  hostnames.
- `kernel/crypto.c` supplies SHA-2, HMAC, HKDF, AES-GCM, ChaCha20-Poly1305,
  X25519, P-256 ECDSA, RSA PKCS#1/PSS and base64.
- `kernel/roots.c` is generated from the system CA bundle by
  `tools/mkroots.py`: 120 roots, 128,549 DER bytes.

## Desktop

- Windows resize from all eight edges and corners, with per-window minimum
  sizes, a work-area clamp, live geometry updates and half/whole-screen snap
  previews.
- The Browser window is now the graphical engine above: tabs, toolbar, URL
  bar, bookmark star, find bar, bookmarks strip, status line and scrollbar.
- The kernel heap is raised from 4 MiB to 24 MiB so a page document, TLS
  records and decoded images fit.

## Tests

`make test` on spiral-vm (KVM): `SELFTEST: PASS 80/80` (up from 70), including
SHA-2/HMAC/HKDF/AEAD/X25519/ECDSA/RSA known-answer vectors, X.509 positive and
negative chains, TLS record/key-schedule tests, HTML/CSS/layout/URL/image
tests, browser tabs/find/zoom/coding, and resize geometry. `make` links the
release kernel.

Not verified: end-to-end HTTPS from inside the guest, because this test VM has
no network adapter; the TLS/X.509 code was exercised by a host harness against
live sites and by in-kernel vectors. No physical machine was available, so the
baseline's physical validation is still outstanding. There is no JavaScript
engine, HTTP/2, POST, proxy, web-font or OCSP/CRL support.
