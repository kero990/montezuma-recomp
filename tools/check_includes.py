#!/usr/bin/env python3
"""Portability guard: find POSIX/system calls whose header is not #include'd.

The build only worked historically because one glibc version happened to pull
<unistd.h> in through <bits/sigstksz.h> (glibc >= 2.40, with _GNU_SOURCE).
On an older glibc the same file fails with `implicit declaration of _exit`.
This scans the sources we maintain (not the lifted code, not vendor) for calls
to POSIX functions and reports the ones whose defining header is missing.

Usage: python3 tools/check_includes.py [--verbose]
Exit code 1 if anything is missing.
"""
import os
import re
import sys

# function -> header that must be included for it
REQUIRED = {}
for fname in (
    "_exit write read close lseek unlink rmdir chdir getcwd access usleep sleep "
    "isatty dup dup2 pipe fork getpid getppid kill sysconf sbrk fsync ftruncate "
    "pread pwrite readlink symlink link execv execvp execl execlp alarm sigsuspend"
).split():
    REQUIRED[fname] = "unistd.h"
for fname in ("open creat fcntl").split():
    REQUIRED[fname] = "fcntl.h"
for fname in ("mkdir stat lstat fstat chmod umask").split():
    REQUIRED[fname] = "sys/stat.h"
for fname in ("mmap munmap mprotect madvise").split():
    REQUIRED[fname] = "sys/mman.h"
for fname in ("opendir readdir closedir".split()):
    REQUIRED[fname] = "dirent.h"
for fname in ("dlopen dlsym dlclose dlerror".split()):
    REQUIRED[fname] = "dlfcn.h"
for fname in ("gettimeofday settimeofday".split()):
    REQUIRED[fname] = "sys/time.h"
for fname in ("pthread_create pthread_join pthread_mutex_lock "
              "pthread_mutex_unlock pthread_mutex_init pthread_mutex_destroy").split():
    REQUIRED[fname] = "pthread.h"
for fname in ("signal sigaction raise sigemptyset sigaddset sigprocmask".split()):
    REQUIRED[fname] = "signal.h"

# Included indirectly by our own headers (win32hle.h etc.) is acceptable as
# long as the chain is stable; list what our headers promise to provide.
PROVIDED_BY_OUR_HEADERS = {
    "signal.h",     # win32hle.h / recomp_types.h use sigset_t? (documented below)
}

INC_RE = re.compile(r'^\s*#\s*include\s*<([^>]+)>', re.M)
CALL_RE = None


def scan(path):
    src = open(path, encoding="utf-8", errors="replace").read()
    # strip block comments and string literals so comments don't count as calls
    body = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    body = re.sub(r"//[^\n]*", " ", body)
    body = re.sub(r'"(?:\\.|[^"\\])*"', '""', body)
    headers = set(INC_RE.findall(src))
    missing = {}
    for fname, hdr in REQUIRED.items():
        if hdr in headers:
            continue
        if re.search(r"(?<![\w.>])" + re.escape(fname) + r"\s*\(", body):
            missing.setdefault(hdr, []).append(fname)
    return headers, missing


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    quiet = "--quiet" in sys.argv
    verbose = "--verbose" in sys.argv
    targets = []
    for sub in ("src", os.path.join("vendor", "win32hle")):
        d = os.path.join(root, sub)
        if not os.path.isdir(d):
            continue
        for name in sorted(os.listdir(d)):
            if name.endswith(".c"):
                targets.append(os.path.join(d, name))

    bad = 0
    for path in targets:
        headers, missing = scan(path)
        rel = os.path.relpath(path, root)
        if not missing:
            if not quiet:
                print("ok    %s" % rel)
            continue
        bad += 1
        print("MISS  %s" % rel)
        for hdr, fns in sorted(missing.items()):
            print("        <%s>  used: %s" % (hdr, ", ".join(sorted(fns))))
        if verbose:
            print("        includes: %s" % ", ".join(sorted(headers)))

    print("%d file(s) with possibly missing includes" % bad)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
