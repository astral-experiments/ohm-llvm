# Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
# See https://llvm.org/LICENSE.txt for license information.
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Exercise Ohm's location coalescing and both Rust and LLVM incremental caches.

On x86-64 Linux, put an Ohm compiler linked against this LLVM on PATH and
run this script. No packages are fetched. A lit IR test alone would miss the
rustc callback that prepares ordinary incremental lib/rlib objects.
"""

import os
from pathlib import Path
import subprocess
import tempfile


SITE = """#[inline(never)]
pub fn site() -> (&'static std::panic::Location<'static>, *const u8) {
    let loc = std::panic::Location::caller();
    (loc, loc.file().as_ptr())
}
"""
MAIN = """fn main() {
    let ((a, pa), (b, pb)) = (left::site(), right::site());
    assert_eq!(pa, std::hint::black_box(a).file().as_ptr());
    assert_eq!(pb, std::hint::black_box(b).file().as_ptr());
    println!("{a} {b} {}", std::ptr::eq(a, b));
}
"""


def test(root):
    for name in ("left", "right", "viewer"):
        (root / name / "src").mkdir(parents=True)
        (root / name / "Cargo.toml").write_text(
            f'[package]\nname = "{name}"\nversion = "0.1.0"\nedition = "2024"\n'
            + (
                '[dependencies]\nleft = { path = "../left" }\n'
                'right = { path = "../right" }\n'
                if name == "viewer"
                else ""
            )
        )
    (root / "Cargo.toml").write_text(
        '[workspace]\nmembers = ["left", "right", "viewer"]\nresolver = "3"\n'
        '[profile.dev]\nopt-level = 1\ndebug = "line-tables-only"\nlto = "off"\n'
    )
    (root / "viewer/src/main.rs").write_text(MAIN)

    # Simulate one dependency monomorphized into both crates. Use include!
    # to control the filename independently of the line and column.
    src = root / "registry/src"
    src.mkdir(parents=True)
    a, b = src / "a.rs", src / "b.rs"
    a.write_text(SITE)
    b.write_text(SITE)

    def include(crate, source):
        (root / crate / "src/lib.rs").write_text(f'include!(env!("{source}"));\n')

    include("left", "SITE_A")
    include("right", "SITE_A")

    # LLD -O0 keeps duplicate private string constants distinct. Otherwise
    # merging the strings can mask a mismatch between a folded filename
    # access and a load from the prevailing record. Only change the final link.
    libdir = subprocess.check_output(["rustc", "--print", "target-libdir"], text=True)
    linker = Path(libdir.strip()).parent / "bin" / "gcc-ld"

    def check(first, shared):
        subprocess.run(
            [
                "cargo",
                "rustc",
                "--offline",
                "-p",
                "viewer",
                "--",
                f"-Clink-arg=-B{linker}",
                "-Clink-arg=-fuse-ld=lld",
                "-Clink-arg=-Wl,-O0",
            ],
            cwd=root,
            env=dict(
                os.environ,
                CARGO_TARGET_DIR=str(root / "target"),
                CARGO_BUILD_BUILD_DIR=str(root / "build"),
                SITE_A=str(a),
                SITE_B=str(b),
            ),
            check=True,
        )
        actual = subprocess.check_output([root / "target/debug/viewer"], text=True)
        expected = f"{src}/{first} {a}:3:15 {str(shared).lower()}\n"
        if actual != expected:
            raise AssertionError(f"expected {expected!r}, got {actual!r}")

    check("a.rs:3:15", True)
    include("left", "SITE_B")
    check("b.rs:3:15", False)
    b.write_text("\n" + SITE)
    check("b.rs:4:15", False)
    b.write_text("\n" + SITE.replace("    let loc", "        let loc"))
    check("b.rs:4:19", False)
    include("left", "SITE_A")
    check("a.rs:3:15", True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as d:
        test(Path(d).resolve())
