# Spiral OS 1.1.3

Networking policy, application-processor work and disk installation.

## New

- **Packet firewall** (`kernel/firewall.c`). One engine owns all packet
  policy: ordered rules matched on direction, protocol, source/destination
  address and port, then a per-protocol default. `fw` in conch and
  `ip fw` both drive it, next to the desktop's firewall panel, and the
  old per-socket policy checks were removed so nothing bypasses the engine.
  A 32-entry reverse-flow table (120 s) lets the replies to an allowed
  outbound TCP/UDP connection — DNS, HTTP, DHCP — back in while the inbound
  default is still drop; DHCP broadcast is keyed as a wildcard address.
  ICMP and ICMPv6 are exempt from the direction defaults, with echo policy
  enforced where the type is known, and explicit rules always win.
  The rule table and its counters are protected by a ticket spinlock.
- **Application-processor work queue** (`smp_queue_work`). The BSP enqueues
  jobs and wakes idle APs with an IPI; each AP drains the queue from its idle
  loop. With one CPU the call fails instead of pretending to run.
- **Disk installer** (`installer_install`, `install N yes`). Writes a GPT with
  a spiralfs system volume and copies the live tree onto it. It refuses the
  disk the live store is running from, and the store itself refuses to
  initialise over a partitioned disk so a snapshot write cannot clobber an
  installed volume.

## Tests

`make test` on spiral-vm (KVM): `SELFTEST: PASS 97/97`. `make test-smp`
with four vCPUs: `SELFTEST: PASS 98/98` (the extra check runs the eight-job
AP work test; it is skipped on a single CPU). A boot with a freshly
truncated disk image passes 97/97 as well; the partitioned-disk guard was
checked with a crafted image (boot line `no disk: partitioned disk, ramfs
only`, image checksum unchanged), and `install 0 yes` on the live store
fails with `install: failed (-16)`.

## Limits

- The installer installs a data/system volume; it does not yet write a
  bootloader, so the result does not boot on its own.
- The IP flow table is keyed by protocol and ports, not addresses, and there
  is no connection tracking or NAT.
- APs run queued jobs from their idle loop; processes are still scheduled on
  the BSP only.
- The ISO is a live image that writes nothing to disk. `v1.1.3` differs from
  `v1.1.2` in the kernel and shell described above.
