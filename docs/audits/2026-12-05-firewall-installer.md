# Audit record: firewall, AP work queue and installer

Three independent audit passes reviewed the commit series that carries this report
(amended later with the ICMP/flow fixes) on 2026-12-05.  Each pass ran the
tree's checks itself; findings were fixed before the next pass.

## Evidence used

* `make test` -> `SELFTEST: PASS 97/97` (single CPU; the AP-work check is
  added only when a second CPU exists).
* `make test-smp` -> `SELFTEST: PASS 98/98` with 4 vCPUs.
* A fresh 32 MiB disk attached to spiral-vm -> `97/97`, including
  `PASS installer`.
* A crafted protective-MBR/GPT image -> boot line
  `no disk: partitioned disk, ramfs only`; the image's SHA-256 was unchanged
  after the boot.
* Serial console: `fw default in drop` then `ip fw icmp on` left
  `fw show` at `default in drop`; `fw icmp drop` made `ping6 ::1` report
  `0 received`, `fw icmp allow` restored `1 received` while the inbound
  default stayed `drop`.
* Serial console: `install 0 yes` on the live store disk refused with
  `install: failed (-16)`, and the raw image stayed unchanged.

## Findings fixed across the passes

1. The installer self-test failed whenever a disk was attached because the
   RAM test device used index 0, the live store's index; it now has no
   registered index and the guard only rejects registered live-store devices.
2. `fw icmp` reset the inbound default through `net_set_firewall`; both
   `fw icmp` and `ip fw icmp` now touch only the ICMP switch.
3. The socket layer kept a second copy of the policy (`firewall_in/out`
   gates), so `fw default` could be contradicted.  The gates and the cached
   `net_info` fields were removed; the engine is the only policy owner.
4. `fw add` filled the lowest free slot after a delete, changing first-match
   order.  Deletes now compact the table and adds append.
5. The protocol parser accepted `6-7` by aliasing both ends of a port range;
   it now accepts a single 0-255 number only.
6. `fw icmp` did not affect IPv6 echo because net6 read the stale mirror
   flag; it now reads `fw_icmp_blocked()`.
7. An inbound default drop discarded DNS/HTTP/DHCP replies.  A 32-entry,
   120 s reverse-flow table admits return traffic when no explicit rule
   matched; broadcast DHCP requests match the server's unicast reply.
8. ICMP/ICMPv6 were subject to the direction defaults, breaking echo and
   neighbour discovery.  They are exempt in the engine; the stack enforces
   the echo switch where the type is known, and explicit rules still win.
9. `fw_status` walked the table while AP jobs could mutate it; it now
   snapshots under the lock.  The rule table and counters are locked.
10. The live store would overwrite a GPT if an installed disk became primary;
    `store_init` now refuses a partitioned disk instead.
11. Documentation counts and ownership claims were corrected (97/97 single
    CPU, 98/98 SMP, no stale 87/87, no duplicate per-CPU rows).

## Remaining gaps recorded, not hidden

* The installer writes a data/system volume (GPT + spiralfs + tree); it does
  not install a bootloader, so a disk installed by it is not bootable.  The
  item is IN PROGRESS.
* Per-CPU process scheduling is still NOT STARTED; APs run queued jobs only.
* The firewall has no general connection tracking or NAT; IPv6 flow entries
  are keyed by protocol and ports, not addresses.
* The `install N yes` success path has not run (spiral-vm exposes one disk,
  which is the live store); only the same function on a RAM disk and the
  live-store refusal were exercised.
* QEMU/BIOS/UEFI and physical-hardware runs are outside this environment.
