"""
PlatformIO post: script: apply CrossPoint's SdFat patches via `git apply`.

The patches in `scripts/sdfat_patches/` make USE_SEPARATE_FAT_CACHE
overridable and invalidate the sector cache after a failed read (see the
file headers). They target SdFat 2.3.1 only.

Unlike JPEGDEC, SdFat is a registry dependency of the SDK, so the script
patches only the copy that the current environment actually builds:
  * the target must live under this project's `.pio/libdeps/<env>/`
  * `library.properties` must say version 2.3.1
  * each target file must hash to the reviewed upstream or patched bytes
Any mismatch fails the build instead of compiling an unreviewed cache.
Upgrading SdFat therefore requires re-reviewing the patches and hashes.

All patches are checked before any file is changed, and already-patched
files are left untouched so incremental builds do not recompile SdFat.
"""

import hashlib
import os
from pathlib import Path
import subprocess
import tempfile


# Reviewed upstream and patched bytes with LF endings. A dependency upgrade requires re-review.
PATCHES = (
    ("0001-invalidate-failed-cache-fill.patch", "src/common/FsCache.cpp",
     "ba4f99dd660c7c6a747b20abcf11354379aa689115d1ee1ad1cf9577706a67bb",
     "f46a551f97c674ab00c9c25385af7c370a776725f17e14502fcc357858f583da"),
    ("0002-allow-separate-fat-cache-override.patch", "src/SdFatConfig.h",
     "7889975cad262158e1623c873730210c41c55c2198830d668952b82e588ff7cc",
     "32104db82acc857b70c7fe20740afbffa9f7dee0a7c685c106febfa989fdbe77"),
    ("0003-fat32-fsinfo-and-recent-free-cache-header.patch", "src/FatLib/FatPartition.h",
     "fb91c81beac2779a0d4b08e886a5fefdf8062b8ad422ccec4e178ae4e88b72e5",
     "fc197619f72b40ea48f8b7c1be460dfd22a6a69c32f5154daf7c502b7ca824db"),
    ("0004-fat32-fsinfo-and-recent-free-cache.patch", "src/FatLib/FatPartition.cpp",
     "36163b3dc4ee985da9a6c6fb99b635fb5b63255d35fa5b3ccc1778db1534c0fe",
     "23a2890076e9d76275b57fdb779f0ad60e6690982dd7e8528ee3042b34eee25a"),
)


def lf_bytes(path):
    return path.read_bytes().replace(b"\r\n", b"\n")


def is_within(path, root):
    # Path.is_relative_to() needs Python 3.9; the documented minimum is 3.8.
    try:
        path.relative_to(root)
        return True
    except ValueError:
        return False


def apply_patches(project_dir, dependency_dir):
    project = Path(project_dir).resolve()
    dependency = Path(dependency_dir).resolve()
    local_root = project / ".pio" / "libdeps"
    if not is_within(dependency, local_root):
        raise RuntimeError("SdFat must be inside this project's .pio/libdeps")
    properties = dependency / "library.properties"
    targets = [properties] + [dependency / patch[1] for patch in PATCHES]
    for target in targets:
        if not is_within(target.resolve(), dependency) or not target.is_file():
            raise RuntimeError("Missing or escaping SdFat patch target: " + target.name)
    if "version=2.3.1" not in properties.read_text().splitlines():
        raise RuntimeError("SdFat patches require version 2.3.1")

    # Git checkouts and registry archives can use different line endings.
    # Verify both directions on temporary LF copies before touching the dependency.
    process_env = {key: os.environ[key] for key in ("HOME", "PATH", "TMPDIR", "LANG") if key in os.environ}
    process_env.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1")
    pending = []
    with tempfile.TemporaryDirectory(prefix="sdfat-check-") as work:
        process_env["GIT_CEILING_DIRECTORIES"] = str(Path(work).parent)
        for name, relative, upstream, patched in PATCHES:
            target = dependency / relative
            source = lf_bytes(target)
            current = hashlib.sha256(source).hexdigest()
            if current not in (upstream, patched):
                raise RuntimeError("Unrecognized SdFat source: " + relative)
            copy = Path(work) / relative
            copy.parent.mkdir(parents=True, exist_ok=True)
            copy.write_bytes(source)
            patch = project / "scripts" / "sdfat_patches" / name
            command = ["git", "apply", "--no-index"]
            if current == patched:
                command.append("--reverse")
            result = subprocess.run(command, cwd=work, input=lf_bytes(patch), env=process_env, capture_output=True)
            if result.returncode:
                raise RuntimeError("SdFat patch does not apply: " + name + "\n" + result.stderr.decode(errors="replace"))
            output = copy.read_bytes()
            expected = upstream if current == patched else patched
            if hashlib.sha256(output).hexdigest() != expected:
                raise RuntimeError("Unexpected SdFat patch result: " + relative)
            if current == upstream:
                pending.append((name, target, output))
    for name, target, output in pending:
        target.write_bytes(output)
        print("Applied SdFat patch: " + name)


def patch_selected_dependency(env):
    # PioArduino's SDK-only pass clears lib_deps; the later app pass resolves them.
    if env.get("ARDUINO_LIB_COMPILE_FLAG") == "Build":
        return
    # A post: script sees the resolved library builders on the first build too.
    selected = [builder for builder in env.GetLibBuilders()
                if builder.name == "SdFat" and builder.is_dependent]
    if len(selected) != 1:
        raise RuntimeError("Expected exactly one selected SdFat dependency")
    dependency = Path(selected[0].path).resolve()
    environment_root = Path(env.subst("$PROJECT_LIBDEPS_DIR")) / env["PIOENV"]
    if not is_within(dependency, environment_root.resolve()):
        raise RuntimeError("SdFat is outside the selected environment's dependencies")
    apply_patches(env["PROJECT_DIR"], dependency)


if "Import" in globals():
    Import("env")  # noqa: F821 -- supplied by SCons
    patch_selected_dependency(env)  # noqa: F821
