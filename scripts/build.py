#!/usr/bin/env python3
"""Build Tanzhen for one or more boards and emit EspHub release artifacts.

Each board is an ESP-IDF build of the repository root with
SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/<vendor>/<board>/sdkconfig.defaults".
Output: <out>/<vendor>_<board>/{app.bin,app.sha256,build.json}.
"""

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
from tempfile import TemporaryDirectory

REPO_ROOT = Path(__file__).resolve().parents[1]
PROJECT_SLUG = "tanzhen"
# Firmware inputs copied into the build directory (the checkout may be read-only, and the
# IDF component manager writes dependencies.lock / managed_components into the project dir).
FIRMWARE_INPUTS = ["CMakeLists.txt", "sdkconfig.defaults", "sdk.version", "main", "components", "boards", "partitions"]

# ESP-IDF image header chip IDs (esp_chip_id_t)
CHIP_IDS = {
    "esp32": 0,
    "esp32s2": 2,
    "esp32c3": 5,
    "esp32s3": 9,
    "esp32c2": 12,
    "esp32c6": 13,
    "esp32h2": 16,
    "esp32p4": 18,
    "esp32c61": 20,
    "esp32c5": 23,
}

ESP_IMAGE_HEADER_MAGIC = 0xE9
ESP_APP_DESC_MAGIC_WORD = 0xABCD5432
REVISION_RE = re.compile(r"^[0-9a-f]{40}$")
SDK_VERSION_RE = re.compile(r'^#define\s+EH_SDK_VERSION\s+"([^"]+)"', re.M)
CONFIG_RE = re.compile(r"^(CONFIG_[A-Z0-9_]+)=(.*)$")


def read_sdk_tag() -> str:
    tag = (REPO_ROOT / "sdk.version").read_text(encoding="utf-8").strip().splitlines()[0].strip()
    if not re.match(r"^v\d+\.\d+\.\d+", tag):
        raise SystemExit(f"Invalid sdk.version tag: {tag!r}")
    return tag


def resolve_revision(explicit: str | None) -> str | None:
    candidate = (explicit or os.environ.get("GITHUB_SHA") or "").strip().lower()
    if candidate:
        if not REVISION_RE.match(candidate):
            raise SystemExit(f"Invalid source revision (expected 40-char lowercase hex): {candidate!r}")
        return candidate
    try:
        res = subprocess.run(
            ["git", "-C", str(REPO_ROOT), "rev-parse", "HEAD"],
            capture_output=True, text=True, check=True,
        )
        sha = res.stdout.strip().lower()
        return sha if REVISION_RE.match(sha) else None
    except Exception:
        return None


def load_manifest() -> dict:
    return json.loads((REPO_ROOT / "project.json").read_text(encoding="utf-8"))


def read_board_config(board_id: str) -> dict:
    defaults = REPO_ROOT / "boards" / board_id / "sdkconfig.defaults"
    if not defaults.is_file():
        raise SystemExit(f"Missing {defaults.relative_to(REPO_ROOT)}")
    config = {}
    for line in defaults.read_text(encoding="utf-8").splitlines():
        match = CONFIG_RE.match(line.strip())
        if match:
            config[match.group(1)] = match.group(2).strip('"')
    soc = config.get("CONFIG_IDF_TARGET")
    if soc not in CHIP_IDS:
        raise SystemExit(f"{board_id}: unsupported CONFIG_IDF_TARGET {soc!r}")
    partitions = config.get("CONFIG_PARTITION_TABLE_CUSTOM_FILENAME")
    if not partitions:
        raise SystemExit(f"{board_id}: missing CONFIG_PARTITION_TABLE_CUSTOM_FILENAME")
    return {"soc": soc, "defaults": defaults, "partitions": REPO_ROOT / partitions}


def app_partition_size(partitions: Path) -> int:
    with partitions.open(encoding="utf-8") as handle:
        for row in csv.reader(handle, skipinitialspace=True):
            if row and not row[0].startswith("#") and row[0] == "app":
                return int(row[4], 0)
    raise SystemExit(f"Missing app partition in {partitions}")


def inspect_app_image(image: bytes, expected_soc: str, max_app_bytes: int) -> dict:
    if len(image) < 288:
        raise SystemExit(f"ESP app image too small ({len(image)} bytes)")
    if image[0] != ESP_IMAGE_HEADER_MAGIC:
        raise SystemExit(f"Invalid ESP image magic: 0x{image[0]:02x}")
    if len(image) > max_app_bytes:
        raise SystemExit(f"App image ({len(image)} bytes) exceeds app partition ({max_app_bytes} bytes)")

    expected_chip_id = CHIP_IDS[expected_soc]
    chip_id = struct.unpack_from("<H", image, 12)[0]
    if chip_id != expected_chip_id:
        raise SystemExit(f"Image chip_id {chip_id} does not match {expected_soc} ({expected_chip_id})")

    app_desc_magic = struct.unpack_from("<I", image, 32)[0]
    if app_desc_magic != ESP_APP_DESC_MAGIC_WORD:
        raise SystemExit(f"Invalid esp_app_desc_t magic: 0x{app_desc_magic:08x}")

    embedded_version = image[48:80].split(b"\0", 1)[0].decode("ascii", errors="strict")
    project_name = image[80:112].split(b"\0", 1)[0].decode("ascii", errors="strict")
    idf_ver_raw = image[144:176].split(b"\0", 1)[0].decode("ascii", errors="strict")
    idf_version = idf_ver_raw[1:] if idf_ver_raw.startswith("v") else idf_ver_raw
    elf_sha256 = image[176:208].hex()
    if elf_sha256 == "0" * 64:
        raise SystemExit("App image has empty app_elf_sha256")

    return {
        "size": len(image),
        "sha256": hashlib.sha256(image).hexdigest(),
        "elf_sha256": elf_sha256,
        "embedded_version": embedded_version,
        "project_name": project_name,
        "idf_version": idf_version,
    }


def read_compiled_sdk_version(description: dict, expected_sdk_tag: str) -> str:
    agent_dir = None
    for raw_path in description.get("build_component_paths", []):
        candidate = Path(raw_path)
        if candidate.name == "eh_agent":
            agent_dir = candidate
            break
    if agent_dir is None:
        raise SystemExit("Compiled build did not include the eh_agent component")
    header = (agent_dir / "include" / "eh_agent.h").read_text(encoding="utf-8")
    match = SDK_VERSION_RE.search(header)
    if not match:
        raise SystemExit(f"Could not read EH_SDK_VERSION from {agent_dir / 'include' / 'eh_agent.h'}")
    sdk_version = match.group(1)
    expected_version = expected_sdk_tag.lstrip("v")
    if sdk_version != expected_version:
        raise SystemExit(f"Compiled eh_agent version {sdk_version!r} != sdk.version {expected_version!r}")
    return sdk_version


def build_board(board_id: str, version: str, revision: str | None, out_root: Path, work: Path, sdk_tag: str) -> Path:
    manifest = load_manifest()
    if board_id not in manifest.get("boards", []):
        raise SystemExit(f"project.json does not declare board {board_id!r}")
    board = read_board_config(board_id)
    max_app_bytes = app_partition_size(board["partitions"])

    project = work / "project"
    project.mkdir()
    for name in FIRMWARE_INPUTS:
        source = REPO_ROOT / name
        if source.is_dir():
            shutil.copytree(source, project / name)
        else:
            shutil.copy2(source, project / name)

    defaults = f"{project / 'sdkconfig.defaults'};{project / 'boards' / board_id / 'sdkconfig.defaults'}"
    build_dir = work / "build"
    env = dict(
        os.environ,
        IDF_TARGET=board["soc"],
        # sccache: keep objects of different SoCs apart (identical Xtensa wrappers hash the same).
        SCCACHE_C_CUSTOM_CACHE_BUSTER=board["soc"],
    )
    subprocess.run(
        [
            "idf.py", "-C", str(project), "-B", str(build_dir),
            f"-DSDKCONFIG={work / 'sdkconfig'}",
            f"-DSDKCONFIG_DEFAULTS={defaults}",
            f"-DPROJECT_VER={version}",
            f"-DEH_SDK_TAG={sdk_tag}",
            "app",
        ],
        env=env,
        check=True,
    )

    description = json.loads((build_dir / "project_description.json").read_text(encoding="utf-8"))
    image = (build_dir / description["app_bin"]).read_bytes()
    info = inspect_app_image(image, board["soc"], max_app_bytes)
    sdk_version = read_compiled_sdk_version(description, sdk_tag)

    target_dir = out_root / board_id.replace("/", "_")
    target_dir.mkdir(parents=True, exist_ok=True)
    (target_dir / "app.bin").write_bytes(image)
    (target_dir / "app.sha256").write_text(f"{info['sha256']}  app.bin\n", encoding="utf-8")
    descriptor = {
        "project_slug": PROJECT_SLUG,
        "project_id": manifest.get("id"),
        "board_id": board_id,
        "soc": board["soc"],
        "version": version,
        "sdk_version": sdk_version,
        "idf_version": info["idf_version"],
        "source_revision": revision,
        "app": {
            "file": "app.bin",
            "size": info["size"],
            "sha256": info["sha256"],
            "elf_sha256": info["elf_sha256"],
        },
    }
    (target_dir / "build.json").write_text(json.dumps(descriptor, indent=2) + "\n", encoding="utf-8")
    print(
        f"Built {PROJECT_SLUG} ({board_id}) v{version}: {info['size']} bytes of {max_app_bytes}, "
        f"SDK {sdk_version}, IDF {info['idf_version']}, sha256 {info['sha256'][:12]}",
        flush=True,
    )
    return target_dir


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("boards", nargs="*", help="Board IDs to build (default: every board in project.json)")
    parser.add_argument("--version", default="0.0.0-dev", help="Release version string")
    parser.add_argument("--revision", help="40-char git commit SHA (defaults to GITHUB_SHA or git HEAD)")
    parser.add_argument("--out", type=Path, default=REPO_ROOT / "dist", help="Output directory")
    parser.add_argument("--sccache", action="store_true", help="Enable sccache compiler launcher")
    args = parser.parse_args()

    sdk_tag = read_sdk_tag()
    revision = resolve_revision(args.revision)
    boards = args.boards or sorted(load_manifest().get("boards", []))

    if args.sccache:
        os.environ["CMAKE_C_COMPILER_LAUNCHER"] = "sccache"
        os.environ["CMAKE_CXX_COMPILER_LAUNCHER"] = "sccache"

    with TemporaryDirectory(prefix="tanzhen-build-") as temp_root:
        root = Path(temp_root)
        if args.sccache:
            os.environ["SCCACHE_BASEDIRS"] = str(root)
        work = root / "work"
        for board_id in boards:
            print(f"::group::build {PROJECT_SLUG} ({board_id})", flush=True)
            work.mkdir()
            try:
                build_board(board_id, args.version, revision, args.out.resolve(), work, sdk_tag)
            finally:
                shutil.rmtree(work)
                print("::endgroup::", flush=True)


if __name__ == "__main__":
    main()
