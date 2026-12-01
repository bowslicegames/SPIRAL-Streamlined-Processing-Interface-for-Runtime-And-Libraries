#!/usr/bin/env python3
"""Emit an Android APK whose classes.dex holds real Dalvik bytecode.

The program is a single class, Lspiral/Hello;, with a static main()V that
prints a string through java.io.PrintStream, then sums 1..5 in a loop and
prints the result.  Spiral's android personality parses this DEX in-kernel
and interprets the bytecode in its DEX virtual machine.

The APK is a ZIP with stored (uncompressed) entries, which is what the
Spiral APK reader accepts.  Usage: mkdex.py OUTPUT
"""
import hashlib
import struct
import sys
import zlib

# --------------------------------------------------------------------- dex

CLASS = "Lspiral/Hello;"
OBJECT = "Ljava/lang/Object;"
SYSTEM = "Ljava/lang/System;"
OUT = "Ljava/io/PrintStream;"
STRING = "Ljava/lang/String;"
VOID = "V"
INT = "I"
PRINTLN_S = "println"
PRINTLN_I = "println"
MAIN = "main"

MSG1 = "hello from Android Dalvik bytecode (DEX VM)"
MSG2 = "1+2+3+4+5 ="

FIELDS = [(SYSTEM, "out", OUT)]
METHODS = [
    (OUT, PRINTLN_S, VOID, [STRING], False),
    (OUT, PRINTLN_I, VOID, [INT], False),
    (CLASS, MAIN, VOID, [], True),
]


def uleb(value):
    out = bytearray()
    while True:
        b = value & 0x7F
        value >>= 7
        if value:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def utf16_len(s):
    return len(s.encode("utf-16-le")) // 2


def align4(n):
    return (n + 3) & ~3


class Dex:
    def __init__(self):
        self.strings = sorted({CLASS, OBJECT, SYSTEM, OUT, STRING, VOID, INT,
                               PRINTLN_S, MAIN, MSG1, MSG2, "out",
                               "(Ljava/lang/String;)V", "(I)V", "()V",
                               "Ljava/io/PrintStream;"},
                              key=lambda s: [ord(c) for c in s])
        self.str_index = {s: i for i, s in enumerate(self.strings)}

        self.types = sorted({CLASS, OBJECT, SYSTEM, OUT, STRING, VOID, INT},
                            key=lambda t: self.str_index[t])
        self.type_index = {t: i for i, t in enumerate(self.types)}

        self.protos = []
        for ret, params in [(VOID, []), (VOID, [STRING]), (VOID, [INT])]:
            shorty = "V" if ret == VOID else ("I" if ret == INT else "L")
            self.protos.append((ret, params, shorty))
        self.protos.sort(key=lambda p: (self.type_index[p[0]],
                                        [self.type_index[x] for x in p[1]]))
        self.proto_index = {(p[0], tuple(p[1])): i for i, p in enumerate(self.protos)}

        self.fields = [(self.type_index[c], self.type_index[t], self.str_index[n])
                       for c, n, t in FIELDS]
        self.fields.sort()

        self.methods = []
        for cls, name, ret, params, has_code in METHODS:
            self.methods.append((self.type_index[cls], self.str_index[name],
                                 self.proto_index[(ret, tuple(params))], has_code))
        self.methods.sort(key=lambda m: (m[0], m[1], m[2]))
        self.main_idx = [i for i, m in enumerate(self.methods) if m[3]][0]

        self.insns = self.build_code()

    # instruction encoding helpers -------------------------------------
    def build_code(self):
        ins = []

        def e(*units):
            ins.extend(u & 0xFFFF for u in units)

        field_out = 0
        m_println_s = [i for i, m in enumerate(self.methods)
                       if m[0] == self.type_index[OUT]
                       and m[1] == self.str_index[PRINTLN_S]][0]
        m_println_i = [i for i, m in enumerate(self.methods)
                       if m[0] == self.type_index[OUT]
                       and m[1] == self.str_index[PRINTLN_I]
                       and self.protos[m[2]][1] == [INT]][0]

        e(0x0062, field_out)                              # sget-object v0, System.out
        e(0x011A, self.str_index[MSG1])                   # const-string v1, msg1
        e(0x206E, m_println_s, 0x0010)                    # println(v0, v1)
        e(0x0212)                                         # const/4 v2, #0   (sum)
        e(0x1312)                                         # const/4 v3, #1   (i)
        loop = len(ins)
        e(0x0290, 0x0302)                                 # add-int v2, v2, v3
        e(0x03D8, 0x0301)                                 # add-int/lit8 v3, v3, #1
        e(0x0413, 5)                                      # const/16 v4, #5
        branch = len(ins)
        e(0x4337, (loop - branch) & 0xFFFF)               # if-le v3, v4, loop
        e(0x206E, m_println_i, 0x0020)                    # println(v0, v2)
        e(0x011A, self.str_index[MSG2])                   # const-string v1, msg2
        e(0x206E, m_println_s, 0x0010)                    # println(v0, v1)
        e(0x000E)                                         # return-void
        return ins

    def code_item(self):
        insns = self.insns
        body = struct.pack("<HHHHII", 5, 0, 2, 0, 0, len(insns))
        body += struct.pack("<%dH" % len(insns), *insns)
        body += b"\x00\x00" * ((4 - len(body) % 4) % 4 // 2)
        return body

    def build(self):
        n_str = len(self.strings)
        n_type = len(self.types)
        n_proto = len(self.protos)
        n_field = len(self.fields)
        n_meth = len(self.methods)

        off = 0x70
        string_ids_off = off; off += 4 * n_str
        type_ids_off = off; off += 4 * n_type
        proto_ids_off = off; off += 12 * n_proto
        field_ids_off = off; off += 8 * n_field
        method_ids_off = off; off += 8 * n_meth
        class_defs_off = off; off += 32
        data_off = align4(off)

        # ---- data: code item
        code = self.code_item()
        code_off = data_off
        cur = data_off + len(code)

        # ---- data: type lists for protos with parameters
        type_lists = {}
        cur = align4(cur)
        for i, (ret, params, shorty) in enumerate(self.protos):
            if not params:
                continue
            type_lists[i] = cur
            cur += 4 + 2 * len(params)
            cur = align4(cur)

        # ---- data: string data
        string_data_off = cur
        string_offsets = {}
        for s in self.strings:
            string_offsets[s] = cur
            enc = s.encode("utf-8")
            blob = uleb(utf16_len(s)) + enc + b"\x00"
            cur += len(blob)

        # ---- data: class data (uses code_off, so it comes after strings)
        class_data_off = cur
        cd = uleb(0) + uleb(0) + uleb(1) + uleb(0)
        cd += uleb(self.main_idx) + uleb(0x0009) + uleb(code_off)
        cur += len(cd)
        cur = align4(cur)
        map_off = cur

        # ---- assemble
        buf = bytearray(data_off)

        for i, s in enumerate(self.strings):
            struct.pack_into("<I", buf, string_ids_off + 4 * i, string_offsets[s])
        for i, t in enumerate(self.types):
            struct.pack_into("<I", buf, type_ids_off + 4 * i, self.str_index[t])
        for i, (ret, params, shorty) in enumerate(self.protos):
            struct.pack_into("<III", buf, proto_ids_off + 12 * i,
                             self.str_index[shorty], self.type_index[ret],
                             type_lists.get(i, 0))
        for i, f in enumerate(self.fields):
            struct.pack_into("<HHI", buf, field_ids_off + 8 * i, *f)
        for i, m in enumerate(self.methods):
            struct.pack_into("<HHI", buf, method_ids_off + 8 * i, m[0], m[2], m[1])

        superclass = self.type_index[OBJECT]
        struct.pack_into("<IIIIIIII", buf, class_defs_off,
                         self.type_index[CLASS], 0x0001, superclass, 0,
                         0xFFFFFFFF, 0, class_data_off, 0)

        data = bytearray()
        data += code
        for i, off_ in sorted(type_lists.items(), key=lambda kv: kv[1]):
            params = self.protos[i][1]
            while len(data) + data_off < off_:
                data += b"\x00"
            data += struct.pack("<I", len(params))
            data += struct.pack("<%dH" % len(params),
                                *[self.type_index[x] for x in params])
        while len(data) + data_off < string_data_off:
            data += b"\x00"
        for s in self.strings:
            data += uleb(utf16_len(s)) + s.encode("utf-8") + b"\x00"
        while len(data) + data_off < class_data_off:
            data += b"\x00"
        data += cd

        # map list
        map_items = [
            (0x0000, 1, 0),
            (0x0001, n_str, string_ids_off),
            (0x0002, n_type, type_ids_off),
            (0x0003, n_proto, proto_ids_off),
            (0x0004, n_field, field_ids_off),
            (0x0005, n_meth, method_ids_off),
            (0x0006, 1, class_defs_off),
            (0x2001, 1, code_off),
            (0x1001, len(type_lists), min(type_lists.values()) if type_lists else 0),
            (0x2002, n_str, string_data_off),
            (0x2000, 1, class_data_off),
            (0x1000, 1, map_off),
        ]
        map_items = [m for m in map_items if m[1] or m[0] in (0x0000, 0x1000)]
        map_items.sort(key=lambda m: m[2])
        map_blob = struct.pack("<I", len(map_items))
        for typ, size, offset in map_items:
            map_blob += struct.pack("<HHII", typ, 0, size, offset)
        while len(data) + data_off < map_off:
            data += b"\x00"
        data += map_blob

        buf += data
        file_size = len(buf)

        buf[0:8] = b"dex\n035\x00"
        struct.pack_into("<I", buf, 32, file_size)
        struct.pack_into("<I", buf, 36, 0x70)
        struct.pack_into("<I", buf, 40, 0x12345678)
        struct.pack_into("<II", buf, 44, 0, 0)
        struct.pack_into("<I", buf, 52, map_off)
        struct.pack_into("<II", buf, 56, n_str, string_ids_off)
        struct.pack_into("<II", buf, 64, n_type, type_ids_off)
        struct.pack_into("<II", buf, 72, n_proto, proto_ids_off)
        struct.pack_into("<II", buf, 80, n_field, field_ids_off)
        struct.pack_into("<II", buf, 88, n_meth, method_ids_off)
        struct.pack_into("<II", buf, 96, 1, class_defs_off)
        struct.pack_into("<II", buf, 104, file_size - data_off, data_off)

        sig = hashlib.sha1(bytes(buf[32:])).digest()
        buf[12:32] = sig
        struct.pack_into("<I", buf, 8, zlib.adler32(bytes(buf[12:])) & 0xFFFFFFFF)
        return bytes(buf)


# --------------------------------------------------------------------- zip

def zip_store(entries):
    out = bytearray()
    central = bytearray()
    for name, data in entries:
        raw = name.encode()
        crc = zlib.crc32(data) & 0xFFFFFFFF
        offset = len(out)
        out += struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, 0, 0, 0, 0,
                           crc, len(data), len(data), len(raw), 0)
        out += raw + data
        central += struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, 0, 0, 0, 0,
                               crc, len(data), len(data), len(raw), 0, 0, 0, 0, 0, offset)
        central += raw
    cd_off = len(out)
    out += central
    out += struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, len(entries), len(entries),
                       len(central), cd_off, 0)
    return bytes(out)


MANIFEST = """<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="org.spiral.hello">
  <application android:label="Spiral DEX demo">
    <activity android:name=".Hello">
      <intent-filter>
        <action android:name="android.intent.action.MAIN"/>
      </intent-filter>
    </activity>
  </application>
</manifest>
"""


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "hello.apk"
    dex = Dex().build()
    apk = zip_store([("AndroidManifest.xml", MANIFEST.encode()),
                     ("classes.dex", dex)])
    with open(out, "wb") as f:
        f.write(apk)
    print("wrote %s (%d bytes, classes.dex %d bytes)" % (out, len(apk), len(dex)))


if __name__ == "__main__":
    main()
