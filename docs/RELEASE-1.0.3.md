## Spiral OS 1.0.3 highlights

> Historical: this describes 1.0.3. The 1.0.next snapshot adds the 802.11
> frame codec, the ivshmem PCI test radio and IPv6 router-advertisement/SLAAC
> tests described in [RELEASE-1.0.next.md](RELEASE-1.0.next.md).

This is a **partial** landing of the requested networking/threading work, not
the full 1.1.0 feature set.  It is versioned as 1.0.3 because the WiFi item is
a control-plane implementation over a deterministic test radio: QEMU exposes
no 802.11 NIC, and the kernel has no PCI/USB wireless driver to attach to real
hardware.

### Kernel threads

* New cooperative kernel-thread subsystem (`kernel/kthread.c`) with independent
  16 KiB kernel stacks and saved kernel contexts.
* `kthread_create`, `kthread_yield`, `kthread_join`, `kthread_exit` and reset
  are tested by a two-thread interleave/join check.
* Threads are explicitly cooperative: the timer does not preempt a kernel
  thread in the middle of a kernel data structure.

### IPv6

* IPv6 address parsing/formatting, link-local generation from the e1000 MAC,
  loopback `::1`, ICMPv6 echo, neighbour solicitation/advertisement and UDP6
  sockets.
* `ipv6 status`, `ipv6 ping ADDRESS`, and `ping6 ADDRESS` replace the old
  "IPv4 only" boundary.
* Tested with loopback ICMPv6 and UDP6 in the kernel self-test.  SLAAC,
  global addresses, IPv6 TCP, DHCPv6 and external-router testing are still
  absent.

### WiFi control plane

* `wifi scan`, `wifi connect SSID [PSK]`, `wifi disconnect` and `wifi status`
  with PSK/open-network control-plane validation (there is no 802.11 WPA2
  handshake), RSSI/channel reporting and a
  scan/associate/disconnect state machine.
* Backend is the deterministic test radio; in 1.0.3 no 802.11 frames are
  transmitted and IP traffic still uses the e1000 path.  A hardware driver can replace the
  backend without changing the callers.

### Verification

* Kernel self-test now reports **56/56**.
* Existing `make test-net`, `make test-storage` and `make test-restore` remain
  green.
* The ISO is built and boot-tested from CD-ROM by the release workflow.
