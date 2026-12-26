"""Exercise the cache with two tiny builds inside cf_run.sh. No R2 writes."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path("scripts").resolve()))
import build_cache as cache


def rejected(reason, action=cache.verify):
    try:
        action()
    except SystemExit as e:
        assert reason in str(e), e
    else:
        raise AssertionError("unexpected cache hit")


with TemporaryDirectory() as tmp:
    os.chdir(tmp)
    cache.EXPECTED = Path("expected.json")
    Path("src").mkdir()
    Path("tests").mkdir()
    Path("scripts").mkdir()
    Path("deps").mkdir()
    os.environ["EVM_DEPS"] = "deps"
    Path("CMakeLists.txt").write_text("""
cmake_minimum_required(VERSION 3.20)
project(cache C)
add_executable(probe src/main.c)
target_compile_definitions(probe PRIVATE TIER=${TIER})
""")
    src = Path("src/main.c")
    src.write_text("int main(void) { return TIER; }\n")
    keys = {}
    for tier in (0, 1):
        os.environ["BUILD_CMAKE_ARGS"] = f"-DTIER={tier}"
        keys[tier] = os.environ["BUILD_KEY"] = cache.key()
        cache.prepare()
        subprocess.run(["cmake", "-B", "build", f"-DTIER={1 - tier}"], check=True)
        rejected("configuration", cache.save)
        subprocess.run(["cmake", "-B", "build", f"-DTIER={tier}"], check=True)
        cache.save()
        cache.BUILD.rename(keys[tier])
    assert keys[0] != keys[1]
    for tier in (0, 1):
        os.environ["BUILD_CMAKE_ARGS"] = f"-DTIER={tier}"
        os.environ["BUILD_KEY"] = cache.key()
        cache.prepare()
        shutil.rmtree(cache.BUILD)
        shutil.copytree(keys[1 - tier], cache.BUILD)
        rejected("inputs")
        shutil.rmtree(cache.BUILD)
        shutil.copytree(keys[tier], cache.BUILD)
        cache.verify()
        assert subprocess.run(["build/probe"]).returncode == tier
        dep = Path("deps/test.a")
        dep.write_text("changed")
        rejected("configuration")
        dep.unlink()
        Path("build/probe").write_bytes(b"stale")
        rejected("contents")
        shutil.rmtree(cache.BUILD)
    src.write_text("int main(void) { return 2; }\n")
    assert cache.key() not in keys.values()
    print("build cache checks passed")
