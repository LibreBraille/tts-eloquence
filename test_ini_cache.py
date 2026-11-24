"""Compare the cached INI reader with upstream, without speech or audio devices.

PROVIDER_DIR is the build.sh output directory (default: ./dist); its build-host
tree holds the patched engine source and libreloq_eci.so."""
from pathlib import Path
import argparse
import concurrent.futures
import ctypes
import os
import random
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent
PROVIDERS = Path(os.environ.get("PROVIDER_DIR", ROOT / "dist")).resolve()
READER = Path("vendor/openevv61/src/eci/lang/eci_iniread.c")


class Reader(ctypes.Structure):
    _fields_ = [("text", ctypes.c_void_p), ("room", ctypes.c_int32),
                ("unused", ctypes.c_int32), ("gap", ctypes.c_char * 0x110),
                ("at", ctypes.c_int32), ("size", ctypes.c_int32)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=PROVIDERS / "build-host")
    parser.add_argument("--library", type=Path)
    args = parser.parse_args()
    source = args.source.resolve()
    library = (args.library or source / "eci/libreloq_eci.so").resolve()
    candidate = (source / READER).read_text()
    reference = candidate
    if "ini_section_cache" in candidate:
        with tempfile.TemporaryDirectory() as directory:
            original = Path(directory) / "reader.c"
            subprocess.run(["patch", "--silent", "--reverse", "--output", str(original),
                            str(source / READER)],
                           input=(ROOT / "patches/0001-cache-immutable-ini-sections.patch").read_bytes(),
                           check=True)
            reference = original.read_text()

    # Access the actual joined immutable INI through local ELF symbols.
    symbols = {}
    for row in subprocess.check_output(["nm", str(library)], text=True).splitlines():
        fields = row.split()
        if len(fields) == 3 and fields[2] in (
                "eciVersion", "delta_lang_ini", "delta_lang_ini_size"):
            symbols[fields[2]] = int(fields[0], 16)
    native = ctypes.CDLL(str(library))
    base = ctypes.cast(native.eciVersion, ctypes.c_void_p).value - symbols["eciVersion"]
    pointer = ctypes.CFUNCTYPE(ctypes.c_void_p)(base + symbols["delta_lang_ini"])()
    size = ctypes.CFUNCTYPE(ctypes.c_int32)(base + symbols["delta_lang_ini_size"])()
    actual = ctypes.string_at(pointer, size)
    synthetic = (b"[alpha]\0key=one\0keyMore=two\0empty=\0dup=first\0dup=second\0\0"
                 b"[beta]\0key=beta\0\0[alpha]\0key=second-section\0\xff")
    blobs = [ctypes.create_string_buffer(actual + b"\0"),
             ctypes.create_string_buffer(synthetic + b"\0")]
    sizes = [len(actual), len(synthetic)]
    stub = r"""
#include <stdlib.h>
#include <stdint.h>
static const char *builtin;
static int32_t builtin_size;
_Thread_local unsigned section_scans;
void set_builtin(const char *p,int32_t n){builtin=p;builtin_size=n;}
unsigned get_scans(void){return section_scans;}
void *cpp_new(uint32_t n){return malloc(n);}
void cpp_delete(void *p){free(p);}
const char *delta_lang_ini(void){return builtin;}
int32_t delta_lang_ini_size(void){return builtin_size;}
"""
    vendor = source / "vendor/openevv61"
    includes = ["-I" + str(p) for p in
                [source / "include", vendor / "include", vendor / "src",
                 *vendor.joinpath("src").rglob("*")] if p.is_dir()]
    with tempfile.TemporaryDirectory() as directory:
        temporary = Path(directory)
        (temporary / "stub.c").write_text(stub)
        libraries = []
        signature = (r"(THIS int32_t ini_stringSearch\(IniFileReader \*r, const char \*want,"
                     r"\s*int32_t from, int32_t limit\)\s*\{)")
        for name, code in (("reference", reference), ("cached", candidate)):
            code, count = re.subn(
                signature, r"\1\n    extern _Thread_local unsigned section_scans;"
                r"\n    if(want[0]=='[')++section_scans;", code)
            assert count == 1, "Could not instrument upstream section search"
            path = temporary / (name + ".c")
            path.write_text(code)
            binary = temporary / (name + ".so")
            subprocess.run(["gcc", "-O2", "-std=gnu11", "-w", "-fPIC", "-shared",
                            *includes, str(path), str(temporary / "stub.c"),
                            "-o", str(binary)], check=True)
            dll = ctypes.CDLL(str(binary))
            dll.ini_getString.argtypes = [ctypes.POINTER(Reader), ctypes.c_char_p,
                                          ctypes.c_char_p]
            dll.ini_getString.restype = ctypes.c_void_p
            dll.cpp_delete.argtypes = [ctypes.c_void_p]
            dll.set_builtin.argtypes = [ctypes.c_void_p, ctypes.c_int32]
            dll.get_scans.restype = ctypes.c_uint
            dll.set_builtin(ctypes.addressof(blobs[0]), sizes[0])
            libraries.append(dll)

        def lookup(dll, blob, length, section, key):
            reader = Reader(ctypes.addressof(blob), 0, 0, b"", 0, length)
            result = dll.ini_getString(ctypes.byref(reader), section, key)
            value = ctypes.string_at(result) if result else None
            if result:
                dll.cpp_delete(result)
            return value, reader.at

        queries = []
        section = None
        for line in actual.replace(b"\n", b"\0").split(b"\0"):
            if line.startswith(b"[") and line.endswith(b"]"):
                section = line[1:-1]
            elif section is not None and b"=" in line:
                queries.extend([(0, section, line.split(b"=", 1)[0])] * 3)
        for section in (b"alpha", b"beta", b"missing", b"", b"alpha ", b"Alpha"):
            for key in (b"key", b"keyMore", b"ke", b"empty", b"dup",
                        b"missing", b"", b"=", b"keyMoreX"):
                queries.extend([(1, section, key)] * 3)

        def compare(query):
            which, section, key = query
            results = [lookup(dll, blobs[which], sizes[which], section, key)
                       for dll in libraries]
            assert results[0] == results[1], (query, results)

        for query in queries:
            compare(query)
        random.Random(211).shuffle(queries)
        for query in queries:
            compare(query)
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(compare, queries))

        # Also exercise cached duplicate/prefix/empty/missing lookups: the
        # synthetic fixture is immutable while registered as the built-in.
        for dll in libraries:
            dll.set_builtin(ctypes.addressof(blobs[1]), sizes[1])
        synthetic_queries = [query for query in queries if query[0] == 1]
        for query in synthetic_queries:
            compare(query)
        for dll in libraries:
            dll.set_builtin(ctypes.addressof(blobs[0]), sizes[0])

        # Same address, size and section header, with moved section boundaries.
        # Arbitrary readers must continue using the uncached parser.
        mutable = ctypes.create_string_buffer(160)
        for data in (
                b"[alpha]\0key=one\0\0[beta]\0key=two\0\xff",
                b"[alpha]\0longer=the-section-is-longer\0key=changed\0\0[beta]\0key=last\0\xff",
                b"[alpha]\0key=short\0\0[beta]\0key=last\0\xff"):
            mutable.raw = data + b"\0" * (160 - len(data))
            for section in (b"alpha", b"beta", b"missing"):
                for key in (b"key", b"longer", b"missing"):
                    results = [lookup(dll, mutable, 160, section, key)
                               for dll in libraries]
                    assert results[0] == results[1], (section, key, results)

        # A cached section must avoid repeated full-blob searches. This fails
        # against the unpatched reader even though its returned values agree.
        _, section, key = next(query for query in queries if query[0] == 0)
        counts = []
        for dll in libraries:
            lookup(dll, blobs[0], sizes[0], section, key)
            before = dll.get_scans()
            for _ in range(5):
                lookup(dll, blobs[0], sizes[0], section, key)
            counts.append(dll.get_scans() - before)
        assert counts == [5, 0], ("Repeated section scans were not removed", counts)
        print(f"INI cache: {len(queries) * 3 + len(synthetic_queries) + 27} identical value/cursor checks; "
              "four threads, mutable blobs, and repeated scans passed")


if __name__ == "__main__":
    main()
