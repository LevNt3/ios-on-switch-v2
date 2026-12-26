import argparse
from pathlib import Path
import shutil
import subprocess

parser = argparse.ArgumentParser()
parser.add_argument('--xcode-env', required=True)
parser.add_argument('--out', required=True)
parser.add_argument('--sign-identifier')
parser.add_argument('--entitlements')
parser.add_argument('source')
args = parser.parse_args()
shutil.copyfile(args.source, args.out)
sign = ['codesign', '-f', '-s', '-', '--timestamp=none']
if args.sign_identifier:
    sign += ['--identifier', args.sign_identifier]
if args.entitlements:
    sign += ['--entitlements', args.entitlements]
subprocess.run([*sign, args.out], check=True)
load_commands = subprocess.check_output(['otool', '-l', args.out], text=True)
if 'platform 2' not in load_commands or 'minos 17.0' not in load_commands:
    raise RuntimeError('ModernADI is not an iOS 17 executable')
symbols = subprocess.check_output(['nm', args.out], text=True)
if (
    ' _uc_version' not in symbols
    or ' _uc_open' not in symbols
    or ' _uc_init_aarch64' not in symbols
    or ' _ipatool_jit_write_protect' not in symbols
):
    raise RuntimeError('ModernADI has no patched static arm64 Unicorn runtime')
if ' _sys_icache_invalidate' in symbols:
    raise RuntimeError('ModernADI calls sys_icache_invalidate (missing DC CVAU on Cortex-A57)')
Path(args.out).chmod(0o755)
