#!/usr/bin/env bash
# Refuse an image that carries a non-baseline instruction this gate knows about.
#
# The OS has to boot on a baseline x86-64 CPU, not only on the machine that
# compiled it.  A gcc that defaults to x86-64-v3 silently put BMI2 in the
# kernel and it raised #UD on QEMU's qemu64; this gate turns that into a build
# failure instead of a field failure.  The Makefile pins the target, and this
# is a second line of defence: a denylist of the families a higher -march
# level can introduce, not a proof that every byte is baseline.  rdrand and
# rdseed are deliberately allowed: arch.c probes CPUID before using either.
set -uo pipefail
cd "$(dirname "$0")/.."

command -v objdump >/dev/null 2>&1 || {
    msg="objdump is required to verify the x86-64 baseline"
    echo "FAIL: $msg" >&2
    [ -n "${GITHUB_ACTIONS:-}" ] && printf '::error::%s\n' "$msg"
    exit 1
}

status=0
for elf in "$@"; do
    if [ ! -f "$elf" ]; then
        echo "FAIL: $elf not found; cannot verify the x86-64 baseline" >&2
        status=1
        continue
    fi
    mnemonics=$(objdump -d "$elf" 2>/dev/null |
                awk -F'\t' 'NF >= 3 { split($3, a, " "); print a[1] }')
    bad=$(printf '%s\n' "$mnemonics" |
          grep -vE '^(verr|verw)$' |
          grep -E '^v|^(bextr|shlx|shrx|sarx|bzhi|pdep|pext|andn|mulx|rorx|blsi|blsr|blsmsk|tzcnt|lzcnt|popcnt|movbe|crc32|adcx|adox|rdpid|invpcid|clflushopt|clwb|cldemote|prefetchw|movdiri|movdir64b|enqcmd|enqcmds|serialize|umonitor|umwait|tpause|ptwrite|monitorx|mwaitx|clzero|rdpru|wbnoinvd|pconfig|hreset|wrmsrns|clui|stui|testui|senduipi|uiret|enclu|encls|enclv|xresldtrk|xsusldtrk|xsave[a-z]*|xrstor[a-z]*|xsetbv|xgetbv|aes[a-z0-9]*|pclmul[a-z0-9]*|sha1[a-z0-9]*|sha256[a-z0-9]*|gf2p8[a-z0-9]*|tile[a-z0-9]*|ldtilecfg|sttilecfg|tdp[a-z0-9]*)$' |
          sort -u | tr '\n' ' ')
    if [ -n "$bad" ]; then
        msg="non-baseline x86-64 instructions in $elf: $bad"
        echo "FAIL: $msg" >&2
        [ -n "${GITHUB_ACTIONS:-}" ] && printf '::error::%s\n' "$msg"
        status=1
    fi
done
exit $status
