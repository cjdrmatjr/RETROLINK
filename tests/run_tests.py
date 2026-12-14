"""Build and run the existing 41 network tests without machine-specific paths."""
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--binary', type=Path, default=ROOT / 'build/server')
parser.add_argument('--build', action='store_true')
parser.add_argument('--sanitizers', action='store_true')
parser.add_argument('--cc', default=os.environ.get('CC', 'gcc'))
parser.add_argument('--output', type=Path, default=ROOT / 'build/test-results.json')
args = parser.parse_args()
(ROOT / 'build').mkdir(exist_ok=True)
binary = args.binary.resolve()
if args.build or args.sanitizers:
    binary.parent.mkdir(parents=True, exist_ok=True)
    flags = ['-std=c11', '-Wall', '-Wextra', '-Wpedantic']
    if args.sanitizers:
        flags += ['-O1', '-g', '-fno-omit-frame-pointer', '-fsanitize=address,undefined']
        os.environ.setdefault('ASAN_OPTIONS', 'detect_leaks=1:abort_on_error=1')
        os.environ.setdefault('UBSAN_OPTIONS', 'halt_on_error=1')
    else:
        flags += ['-O2']
    subprocess.run([*shlex.split(args.cc), *flags, str(ROOT / 'server.c'), '-o', str(binary)], check=True)
if not binary.is_file():
    parser.error(f'Executable not found: {binary}. Use --build or --binary.')

os.environ['RETRO_SERVER'] = str(binary)
sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_core
import test_full_c

for module in (test_core, test_full_c):
    module.ROOT = ROOT
    module.BINARY = binary


class Result(unittest.TextTestResult):
    def __init__(self, *a, **kw):
        super().__init__(*a, **kw)
        self.records = []

    def addSuccess(self, test):
        super().addSuccess(test)
        self.records.append({'test': test.id(), 'description': test.shortDescription(), 'result': 'PASS'})

    def addError(self, test, err):
        super().addError(test, err)
        self.records.append({'test': test.id(), 'result': 'ERROR'})

    def addFailure(self, test, err):
        super().addFailure(test, err)
        self.records.append({'test': test.id(), 'result': 'FAIL'})

    def addSkip(self, test, reason):
        super().addSkip(test, reason)
        self.records.append({'test': test.id(), 'result': 'SKIP', 'reason': reason})


suite = unittest.TestSuite(unittest.defaultTestLoader.loadTestsFromModule(m) for m in (test_core, test_full_c))
started = time.monotonic()
result = unittest.TextTestRunner(verbosity=2, resultclass=Result).run(suite)
evidence = {
    'finished_utc': datetime.now(timezone.utc).isoformat(),
    'passed': result.wasSuccessful(),
    'tests_run': result.testsRun,
    'elapsed_seconds': round(time.monotonic() - started, 3),
    'build': 'asan-ubsan' if args.sanitizers else 'normal-or-provided-binary',
    'source_hashes': {'server.c': hashlib.sha256((ROOT / 'server.c').read_bytes()).hexdigest()},
    'tests': result.records,
}
args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_text(json.dumps(evidence, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')
sys.exit(0 if result.wasSuccessful() else 1)
