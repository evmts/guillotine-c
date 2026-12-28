"""Build and kill MLOAD/PUSH/SAR mutants in a temporary Cloudflare source copy."""
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile


def run(root, mutant=None):
    subprocess.run(["ninja", "-C", "build", "guillotine_c_tests"], cwd=root, check=True)
    result = subprocess.run(["build/guillotine_c_tests"], cwd=root, text=True, stderr=subprocess.PIPE)
    if mutant is None:
        if result.returncode:
            raise SystemExit(result.stderr)
    elif result.returncode != -signal.SIGABRT or "check_load_sar" not in result.stderr:
        raise SystemExit(f"{mutant} survived or failed unexpectedly: {result.stderr[:1000]}")
    else:
        print(f"rejected mutant: {mutant}")


mutants = {
    "expand only eight bytes": ("MEM(TOP, 32);", "MEM(TOP, 8);"),
    "logical shift": ("(int64_t)__builtin_bswap64(high)", "__builtin_bswap64(high)"),
    "omit byte swap": ("__builtin_bswap64(high)", "high"),
}
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    for directory in ("src", "tests"):
        shutil.copytree(directory, root / directory)
    shutil.copy("CMakeLists.txt", root)
    subprocess.run(["cmake", "-B", "build", "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                    "-DFORCE_TIER1=ON"], cwd=root, check=True)
    run(root)
    path = root / "src/vm.c"
    source = path.read_text()
    start = source.index("H(mload_push_sar) {")
    end = source.index("H(dup_add_mload)", start)
    handler = source[start:end]
    for label, (old, new) in mutants.items():
        if handler.count(old) != 1:
            raise SystemExit(f"refresh mutation site: {label}")
        path.write_text(source[:start] + handler.replace(old, new) + source[end:])
        run(root, label)
