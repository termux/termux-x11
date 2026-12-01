# Embeds MiniDebugInfo (an xz-compressed symbol table of the functions missing from .dynsym) as .gnu_debugdata,
# so tombstones and debuggerd backtraces show function names even after the library is stripped.
# Usage: minidebuginfo.py <lib.so> <llvm-nm> <llvm-objcopy>
import lzma, os, subprocess, sys, tempfile

library, nm, objcopy = sys.argv[1:]


def functions(*args):
    output = subprocess.run([nm, *args, '--defined-only', '--format=posix', library], check=True, capture_output=True, text=True).stdout
    return {fields[0] for fields in map(str.split, output.splitlines()) if fields[1] in ('T', 't')}


with tempfile.TemporaryDirectory() as tmp:
    mini, keep, compressed = (os.path.join(tmp, name) for name in ('mini', 'keep', 'mini.xz'))
    with open(keep, 'w') as f:
        f.write('\n'.join(sorted(functions() - functions('-D'))) + '\n')
    subprocess.run([objcopy, '--only-keep-debug', library, mini], check=True)
    subprocess.run([objcopy, '--strip-debug', '--remove-section=.comment', '--remove-section=.gdb_index',
                    f'--keep-symbols={keep}', '--strip-unneeded', mini], check=True)
    with open(mini, 'rb') as src, open(compressed, 'wb') as dst:
        dst.write(lzma.compress(src.read(), preset=9))
    subprocess.run([objcopy, '--remove-section=.gnu_debugdata', f'--add-section=.gnu_debugdata={compressed}', library], check=True)
