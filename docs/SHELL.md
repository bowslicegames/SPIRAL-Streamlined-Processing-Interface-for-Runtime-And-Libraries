# conch — the Spiral shell

`conch` is written from scratch against the kernel's own `fs`, `stream` and
`proc` interfaces. It is not bash, and it does not pretend to be: the grammar is
small, documented, and enforced.

```
conch 1.1.4 - type help for builtins, compat for the compatibility matrix

conch:/
```

The prompt shows the working directory, and a red `!` after it when the previous
command exited non-zero:

```
conch:/! echo survived-fault:$?
survived-fault:139
```

## Grammar

A command line is a sequence of pipelines separated by `;`, `&&` or `||`:

```
cmd args | cmd args > file ; cmd && cmd || cmd
```

* `cmd1 | cmd2` — pipe stdout of `cmd1` into stdin of `cmd2` (up to 8 stages; pipe buffers grow on demand up to 4 MiB, readers up to 8 MiB).
* `cmd > file` — truncate and write stdout to a file.
* `cmd >> file` — append stdout to a file.
* `cmd < file` — read stdin from a file.
* `cmd1 ; cmd2` — run both, unconditionally. Each segment is tokenized and
  expanded only when it is about to run, so `$?` is correct inside a list
  (`false; echo $?` prints `1`).
* `cmd1 && cmd2` — run `cmd2` only if `cmd1` succeeded.
* `cmd1 || cmd2` — run `cmd2` only if `cmd1` failed.
* `# comment` — the rest of the line is ignored.

Only stdout is redirected. There is no `2>`, no `&>`, no here-documents and no
process substitution.

## Words, quoting and expansion

| Syntax | Meaning |
|---|---|
| `plain` | literal word |
| `"double quoted"` | spaces preserved; `$VAR` expands; `\\` escapes |
| `'single quoted'` | everything literal, no expansion |
| `a\\ b` | backslash escapes the next character |
| `$NAME`, `${NAME}` | shell variable |
| `$?` | exit status of the last pipeline |
| `$PWD` | current directory |
| `$0` | `conch` |
| `$$` | `1` (a placeholder, not a PID) |
| `*` | glob: any run of characters, matched against the ramfs |
| `?` | glob: exactly one character |

Unset variables expand to nothing. Globs that match nothing stay literal, so
`echo *.none` prints `*.none` rather than failing.

```
conch:/ echo $USER
root
conch:/ set GREETING=hello
conch:/ echo "$GREETING world"
hello world
conch:/ ls /bin/hel*
/bin/hello  /bin/hello.exe  /bin/hello.macho
```

## Line editing

* Printable characters insert at the cursor; typing at the end echoes directly.
* Backspace deletes; Delete deletes forward; Left/Right/Home/End move.
* Up/Down walk the 64-entry history (duplicates of the previous line are not
  stored).
* Tab completes a command or path from the current directory and `/bin`.
* Ctrl-C abandons the line (`input_clear_ctrl_c` is also checked before a
  process starts).

## Builtins

`help` lists them; `help NAME` describes one.

| Command | Description |
|---|---|
| `help` | list commands or describe one |
| `echo` | write arguments to output (`-n` for no newline) |
| `pwd` | print the working directory |
| `cd` | change directory |
| `ls` | list directory (`-l`, `-a`) |
| `cat` | concatenate files to output (or stdin) |
| `head` | first lines (`-n N`) |
| `tail` | last lines (`-n N`) |
| `wc` | count lines, words, bytes (`-l -w -c`) |
| `grep` | search lines for a pattern (`-i`, `-n`, `-c`) |
| `touch` | create a file if missing (never truncates an existing one) |
| `mkdir` | create directories (`-p`) |
| `rm` | remove files (`-r`, `-f`) |
| `cp` | copy a file |
| `mv` | move or rename a file |
| `tree` | recursive listing |
| `df` | ramfs and disk-store usage |
| `file` | identify binary formats and their runner |
| `compat` | show the compatibility matrix |
| `run` | execute a binary with its native runner |
| `which` | locate a command |
| `ps` | list processes |
| `mem`, `free` | kernel heap and frame statistics |
| `uname` | system information (`-a`) |
| `uptime` | time since boot |
| `date` | read the CMOS clock |
| `mount` | list the ramfs, initrd and disk store |
| `env` | print shell variables |
| `set`, `export` | set variables (`NAME=VALUE`) |
| `unset` | remove a variable |
| `alias` | define or list aliases |
| `history` | command history |
| `trace` | toggle syscall tracing |
| `syscalls` | list the implemented ABI surface |
| `bench` | microbenchmarks |
| `selftest` | run the kernel test suite |
| `ip` | show or set networking: `ip dhcp`, `ip set ADDR/PREFIX GATEWAY`, `ip dns ADDR`, `ip fw inbound|outbound|icmp on|off` |
| `ping` | `ping HOST [COUNT]` — resolves a name or takes a literal address |
| `http` | `http get URL` or `http serve [PORT]` (serves `/home/user/www`) |
| `netstat` | adapter state, traffic counters, firewall and open sockets |
| `install` | `N yes` installs a bootable system on disk N; `N dual yes` keeps the disk and adds Spiral beside it ([INSTALL.md](INSTALL.md)) |
| `sync` | commit the ramfs to the ATA snapshot store now |
| `store` | disk, capacity, snapshot generation, records and auto-save state |
| `baseline` | measured hardware baseline targets and limits for this machine |
| `platform` | firmware, CPU, memory, ACPI, PCI, storage and display details |
| `app` | `list`, `info NAME`, `install FILE`, `import`, `run NAME`, `remove NAME` |
| `softboot` | `list` sections, restart one, or `rolling` restart all of them |
| `desktop` | desktop `status`, `open`/`close` windows, `files`, `edit`, `toast`, `kbd`, `touch`, `snap`, `settings`, `tap`, `perf`, `reset` |
| `clear` | clear the screen |
| `version` | version and build stamp |
| `exit` | leave the shell (prints how to stop the machine) |
| `reboot`, `halt`, `poweroff` | stop or restart the machine |
| `true`, `false` | return success/failure |

### Soft reboot and the desktop

`softboot list` prints every restartable section with its state, restart count
and last restart time; `softboot <section>` restarts exactly that one and
`softboot rolling` restarts all of them one at a time. The sections are
`console`, `fs`, `storage`, `network`, `input`, `graphics`, `shell`, `desktop`
and `personas`; `core` is listed but not restartable. Restarting `storage`
re-reads the last ATA snapshot (unsaved RAM changes are discarded) and
rescans `/apps`; restarting `network` re-probes the NIC and starts DHCP again.

`desktop status` reports the framebuffer, the window list and its state, the
pointer source, the touch/snap switches and the keyboard/mouse/touch
counters. `desktop open
term|files|editor|system|sections|network|browser|settings` and `desktop
close ...` manage windows;
`desktop files PATH` opens Files at a directory; `desktop edit PATH` opens a
file in the editor; `desktop toast TEXT` shows a toast; `desktop kbd` toggles
the on-screen keyboard; `desktop touch on|off|toggle` mutes or resumes the
COM2 digitizer; `desktop snap on|off|toggle` controls edge snapping;
`desktop settings` opens the Settings window; `desktop tap X Y` injects a
click; `desktop perf` times full repaints, a 180x60 dirty rectangle and 1000
idle presents; and `desktop reset` rebuilds the window manager. `touch` and
`snap` write the same `/home/user/.config/desktop.conf` as the Settings
window, so the choice survives a desktop restart and (with a disk-backed
snapshot) a reboot. See [DESKTOP.md](DESKTOP.md).

## Storage and packages

The ramfs is committed to the attached ATA disk as a two-slot, CRC-checked
snapshot. The desktop autosaves 2.5 seconds after a change; these commands do
it explicitly:

```
conch:/ sync
sync: 45135 bytes, 24 records, generation 3, 14 ms
conch:/ store
store: /dev/sda   QEMU HARDDISK (ahci)
  capacity   16380 KiB (65536 sectors)
  snapshot   45135 bytes, 24 records, generation 3, slot A
  free       16274 KiB
  syncs      1 write, last 14 ms (ok)
  mutated    4 filesystem operations since boot
conch:/ app install /bin/hello.exe
installed Hello: PE32+ (Windows (x86_64)) -> /apps/hello/hello.exe
  saved to disk
conch:/ app list
apps: 8 installed under /apps
  ...
```

Without a disk, `store` reports `no disk`, `sync` prints an error and exits
1, and `app install` still works but the package disappears on reboot.

## Installing and running packages

`app import` re-scans `/home/user/import`, where an `APPS_TAR` build's
`-fw_cfg name=opt/spiral/apps,file=apps.tar` inbox is unpacked at boot; the
boot already installs its executable top-level files. The tar is capped at
2 MiB; each file still goes through the normal `app install` path and is
committed to the snapshot.

`app install FILE` copies one self-contained binary into `/apps/<slug>/`, writes
its `app.conf` manifest and commits the store. `app run NAME` executes it through
its personality, and the desktop launcher lists it with a `RUN` badge (or
`INFO` for catalogue-only formats such as ARM64 iOS). `app remove NAME` deletes
the directory recursively. The registry is a directory scan at boot, so no
separate database is needed.

```
conch:/ app install /bin/hello.exe
conch:/ app run hello
hello from a Windows PE32+ binary (imports bound by Spiral)
```

There are no dependencies, signatures or upgrades; `.deb` and `.rpm` are still
inspection-only. A file over 4 MiB makes `sync` fail with a message instead of
silently leaving it out of the snapshot. See [COMPATIBILITY.md](COMPATIBILITY.md).

## Running programs

Any word that is not a builtin or an alias is resolved as a file: first as a
path, then as `/bin/NAME`. The kernel identifies the format and dispatches to its
personality:

```
conch:/ run /bin/hello          # Linux ELF64
conch:/ run /bin/hello.exe      # Windows PE32+
conch:/ run /bin/hello.macho    # Mach-O 64
conch:/ run /apps/hello.apk     # Android DEX in the VM
conch:/ hello                   # /bin/hello, same thing
```

Exit statuses:

| Status | Meaning |
|---|---|
| 0 | success |
| 1 | general failure |
| 2 | usage/syntax error |
| 126 | found but not a file |
| 127 | command not found |
| 131 | SIGTRAP (bad user trap) |
| 132 | SIGILL (illegal instruction) |
| 136 | SIGFPE (divide by zero) |
| 139 | SIGSEGV (bad user memory access) |

A faulting foreign program never takes down the shell:

```
conch:/ run /bin/fault
fault test: writing to address 0x0 ...
  [linux] pid 104 (fault) killed: segmentation fault at rip=000000000040102c
          faulting address: 0000000000000000
conch:/ echo $?
139
```

## Aliases

```
conch:/ alias ll='ls -l'
conch:/ ll /bin
```

Aliases expand recursively up to 8 levels, which prevents loops.

## Limits

* 48 tokens per line, 48 argv entries per command; 192 bytes per word.
* 8 pipeline stages; pipes grow to 4 MiB, block readers to 8 MiB.
* `ls -l` shows the modes stored in the initrd: `0755` for `bin/` and `apps/`,
  `0644` for everything else.
* 32 shell variables (40-byte names, 200-byte values) and 16 aliases.
* No `$(...)`, no backticks, no brace expansion, no `~`, no job control, no
  subshells, no `export` to child environments (foreign programs receive
  `argc`/`argv`/`envp`, with an empty environment).
