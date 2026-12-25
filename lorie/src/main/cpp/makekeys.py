#!/usr/bin/env python3
# Port of libx11/src/util/makekeys.c, so that the build needs no host C compiler.
#
# Copyright 1990, 1998  The Open Group
#
# Permission to use, copy, modify, distribute, and sell this software and its
# documentation for any purpose is hereby granted without fee, provided that
# the above copyright notice appear in all copies and that both that
# copyright notice and this permission notice appear in supporting
# documentation.
#
# The above copyright notice and this permission notice shall be included
# in all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
# OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
# MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
# IN NO EVENT SHALL THE OPEN GROUP BE LIABLE FOR ANY CLAIM, DAMAGES OR
# OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
# ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
# OTHER DEALINGS IN THE SOFTWARE.
#
# Except as contained in this notice, the name of The Open Group shall
# not be used in advertising or otherwise to promote the sale, use or
# other dealings in this Software without prior written authorization
# from The Open Group.

"""Prints ks_tables.h, the hash tables for XStringToKeysym and XKeysymToString."""
import re
import sys

KTNUM = 4000
MIN_REHASH = 15
MATCHES = 10

NUMBER = re.compile(r"#define\s*(\S+)\s*0x([0-9a-fA-F]+)")
EVDEV = re.compile(r"#define\s*(\S+)\s*_EVDEVK\(0x([0-9a-fA-F]+)")
ALIAS = re.compile(r"#define\s*(\S+)\s+(\S+)")


def parse(paths):
    keysyms, values = [], {}
    for path in paths:
        with open(path, encoding="latin-1") as header:
            for line in header:
                value = None
                for pattern, base in ((NUMBER, 0), (EVDEV, 0x10081000)):
                    match = pattern.match(line)
                    if match and "XK_" in match[1]:
                        value = int(match[2], 16) + base
                        break
                else:
                    match = ALIAS.match(line)
                    if not (match and "XK_" in match[1] and "XK_" in match[2]):
                        continue
                    value = values.get(match[2].replace("XK_", "", 1))
                    if value is None:
                        print(f"can't find matching definition for keysym {match[1]}", file=sys.stderr)
                        continue
                name = match[1].replace("XK_", "", 1)
                if value == 0xffffff:  # XK_VoidSymbol
                    value = 0
                if value > 0x1fffffff:
                    print(f"ignoring illegal keysym ({name}, {value:x})", file=sys.stderr)
                    continue
                keysyms.append((name, value))
                values[name] = value
                if len(keysyms) == KTNUM:
                    sys.exit("makekeys: too many keysyms!")
    return keysyms


def probe(table, hashed, z, same=lambda entry: False):
    """Returns the slot for the hash and the number of rehashes, (None, 0) if the table has no room."""
    first = j = hashed % z
    k = 0
    while table[j] is not None and not same(table[j]):
        j = (j + first + 1) % z
        if j == first:
            return None, 0
        k += 1
    return j, k


def table_size(hashes, unique):
    """Picks the size with the shortest rehash chain among the first MATCHES good enough ones."""
    best_rehash, best_size, found = len(hashes), 0, 0
    for z in range(len(hashes), KTNUM):
        table, longest = [None] * z, 0
        for hashed in hashes:
            j, k = probe(table, hashed, z, (lambda entry: entry == hashed) if unique else lambda entry: False)
            if j is None:
                break
            if table[j] is None:
                table[j] = hashed
                longest = max(longest, k)
        else:
            if longest < MIN_REHASH:
                if longest < best_rehash:
                    best_rehash, best_size = longest, z
                found += 1
                if found >= MATCHES:
                    break
    if not best_size:
        sys.exit("makekeys: failed to find small enough hash!\nTry increasing KTNUM")
    return best_size, best_rehash + 1


def rows(offsets):
    return ",\n".join(", ".join(f"0x{offset or 0:04x}" for offset in offsets[i:i + 8])
                      for i in range(0, len(offsets), 8))


def main():
    keysyms = parse(sys.argv[1:])
    signatures = []
    for name, _ in keysyms:
        signature = 0
        for c in name:
            signature = ((signature << 1) + ord(c)) & 0xffffffff
        signatures.append(signature)

    print("/* This file is generated from keysymdef.h. */\n/* Do not edit. */\n")

    size, max_hash = table_size(signatures, False)
    offsets, indexes, position = [None] * size, [], 1
    print("#ifdef NEEDKTABLE\nconst unsigned char _XkeyTable[] = {\n0,")
    for i, ((name, value), signature) in enumerate(zip(keysyms, signatures)):
        j, _ = probe(offsets, signature, size)
        # the offsets are unsigned short in C, and wrap the same way
        offsets[j] = position & 0xffff or None
        indexes.append(position & 0xffff)
        data = [(signature >> 8) & 0xff, signature & 0xff] + list(value.to_bytes(4, "big"))
        print("".join(f"0x{byte:02x}, " for byte in data) + "".join(f"'{c}'," for c in name)
              + ("0" if i == len(keysyms) - 1 else "0,"))
        position += 7 + len(name)
    print(f"}};\n\n#define KTABLESIZE {size}\n#define KMAXHASH {max_hash}\n")
    print(f"static const unsigned short hashString[KTABLESIZE] = {{\n{rows(offsets)}\n}};\n#endif /* NEEDKTABLE */")

    size, max_hash = table_size([value for _, value in keysyms], True)
    offsets, stored = [None] * size, [None] * size
    for i, (_, value) in enumerate(keysyms):
        j, _ = probe(stored, value, size, lambda entry: entry == value)
        if stored[j] is None:
            stored[j] = value
            offsets[j] = (indexes[i] + 2) & 0xffff
    print(f"\n#ifdef NEEDVTABLE\n#define VTABLESIZE {size}\n#define VMAXHASH {max_hash}\n")
    print(f"static const unsigned short hashKeysym[VTABLESIZE] = {{\n{rows(offsets)}\n}};\n#endif /* NEEDVTABLE */")


if __name__ == "__main__":
    main()
