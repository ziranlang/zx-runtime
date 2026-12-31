"""Assemble the actual switch for Mach-O without an Apple SDK or system headers."""
import os
from pathlib import Path
import subprocess
import tempfile

source = Path('src/zx/context.c').read_text()
macros = source[source.index('/* Mach-O'):source.index('#if defined(_WIN32)\n\ntypedef struct')]
for arch, flag in [('arm64', '__aarch64__'), ('x86_64', '__x86_64__')]:
    # Include the entire conditional around the native x86-64 switch.
    start = source.index('\n', source.index('#elif defined(' + flag + ')')) + 1
    assembly = source[start:source.index('static void *context_make', start)]
    with tempfile.TemporaryDirectory() as directory:
        obj = Path(directory) / 'context.o'
        subprocess.run([os.getenv('CLANG', 'clang'), '-target', arch + '-apple-macos11',
                        '-x', 'c', '-c', '-', '-o', obj], text=True, input=macros + assembly, check=True)
        symbols = subprocess.check_output([os.getenv('NM', 'nm'), '-g', obj], text=True)
        assert ' T _zx_context_switch' in symbols, symbols
        print(arch, symbols.strip())
