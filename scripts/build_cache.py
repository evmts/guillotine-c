"""Bind a cfbox build to its source, requested CMake options and container."""
import hashlib
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys

BUILD = Path("build")
MANIFEST = BUILD / ".guillotine-cache.json"
EXPECTED = Path("/tmp/guillotine-cache-inputs.json")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def files(paths, exclude=None):
    result = {}
    for path in paths:
        entries = sorted(path.rglob("*")) if path.is_dir() else [path]
        for p in entries:
            if p.is_file() and p != exclude and "__pycache__" not in p.parts:
                result[str(p)] = digest(p.read_bytes())
    return result


def options():
    args = shlex.split(os.environ.get("BUILD_CMAKE_ARGS", "-DCMAKE_BUILD_TYPE=Release"))
    if any(not arg.startswith("-D") or "=" not in arg for arg in args):
        sys.exit("BUILD_CMAKE_ARGS must contain CMake -D assignments")
    return args


def key():
    # These are the inputs uploaded from the host. The dependency bundle and
    # worker CPU are only available in the container and checked separately.
    source = files(map(Path, ("CMakeLists.txt", "src", "tests", "scripts")))
    return digest(json.dumps([source, options()], sort_keys=True).encode())


def inputs():
    def output(*args):
        return subprocess.check_output(args, stderr=subprocess.STDOUT)

    commands = output("ninja", "-C", "build", "-t", "commands")
    cc = os.environ["CC"]
    target = ["-march=native"] if b"-march=native" in commands else []
    return {
        "source_and_options": key(),
        "commands": digest(commands),
        "compiler": digest(output(cc, "-###", *target, "-x", "c", "-fsyntax-only", "/dev/null")),
        "packages": digest(output("dpkg-query", "-W", "clang-19", "lld-19", "cmake",
                                  "ninja-build", "libgmp-dev", "libssl-dev", "libc6-dev",
                                  "libstdc++6")),
        "dependencies": files([Path(os.environ["EVM_DEPS"])]),
    }


def require(actual, expected, what):
    if actual != expected:
        sys.exit(f"Build cache {what} mismatch. Rebuild with matching BUILD_CMAKE_ARGS and USE_BUILD_CACHE=0.")


def prepare():
    require(key(), os.environ["BUILD_KEY"], "uploaded source")
    if BUILD.exists():
        sys.exit("Cache preparation requires a clean container build directory")
    subprocess.run(["cmake", "-B", "build", "-G", "Ninja", *options()], check=True)
    EXPECTED.write_text(json.dumps(inputs()))


def save():
    expected = json.loads(EXPECTED.read_text())
    require(inputs(), expected, "configuration")
    subprocess.run(["ninja", "-C", "build"], check=True)
    require(inputs(), expected, "build inputs")
    MANIFEST.write_text(json.dumps({"inputs": expected, "files": files([BUILD], MANIFEST)}))


def verify():
    expected = json.loads(EXPECTED.read_text())
    manifest = json.loads(MANIFEST.read_text())
    require(manifest["inputs"], expected, "inputs")
    require(files([BUILD], MANIFEST), manifest["files"], "contents")
    require(inputs(), expected, "configuration")


if __name__ == "__main__":
    if sys.argv[1] == "key":
        print(key())
    else:
        {"prepare": prepare, "save": save, "verify": verify}[sys.argv[1]]()
