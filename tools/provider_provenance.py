# SPDX-License-Identifier: GPL-3.0-or-later
"""Resolve and identify the source roots CMake actually configures."""
from __future__ import annotations
import json
import re
from pathlib import Path
import subprocess
import sys

PROVIDERS = {
    "gc-wii-core": "WIILLR_CORE_SOURCE_DIR",
    "powerpc-recomp-core": "WIILLR_POWERPC_SOURCE_DIR",
    "arm-recomp-core": "WIILLR_ARM_SOURCE_DIR",
    "recomp-ui": "WIILLR_UI_SOURCE_DIR",
    "recomp-input-core": "RECOMP_INPUT_CORE_ROOT",
    "recomp-diagnostics-core": "WIILLR_DIAGNOSTICS_SOURCE_DIR",
    "recomp-persistence-core": "WIILLR_PERSISTENCE_SOURCE_DIR",
    "recomp-presentation-core": "WIILLR_PRESENTATION_SOURCE_DIR",
    "recomp-compression-core": "WIILLR_COMPRESSION_SOURCE_DIR",
    "recomp-audio-core": "WIILLR_AUDIO_SOURCE_DIR",
    "recomp-mod-core": "WIILLR_MOD_SOURCE_DIR",
    "recomp-image-core": "WIILLR_IMAGE_SOURCE_DIR",
    "recompcore": "WIILLR_DSP_DONOR_SOURCE",
    "bluewake": "WIILLR_DSP_HOST_SOURCE",
}

def verify_recorded_gitlinks(root: Path, specification: dict) -> None:
    """Check engine declarations; explicit overrides have their own identity."""
    names = tuple(name for name in PROVIDERS if name not in ("recompcore", "bluewake"))
    paths = ["external/" + name for name in names]
    records = subprocess.check_output(
        ["git", "-C", str(root), "ls-tree", "HEAD", "--", *paths], text=True)
    pins = {}
    for line in records.splitlines():
        fields, path = line.split("\t", 1)
        mode, kind, revision = fields.split()
        if mode == "160000" and kind == "commit":
            pins[path] = revision
    for name, path in zip(names, paths):
        if pins.get(path) != specification["providers"][name]["revision"]:
            raise ValueError("Recorded provider revision differs from engine gitlink: " + name)


def resolve(root: Path, inputs: Path | None, game: bool, definitions: list[str]) -> dict:
    overrides = dict(item.split("=", 1) for item in definitions)
    specification = json.loads((root / "tools/build-inputs.json").read_text())
    verify_recorded_gitlinks(root, specification)
    manifest = json.loads((inputs / "inputs.json").read_text()) if inputs else {}
    result = {}
    for name, variable in PROVIDERS.items():
        bundled = inputs / "deps" / name if inputs else None
        # Engine gitlinks own the shared implementation. Historical catalog
        # bundles may supply donor sources, never substitute older cores/UI.
        selected_bundle = bundled and name in ("recompcore", "bluewake") and bundled.is_dir()
        path = Path(overrides.get(variable, str(bundled if selected_bundle else root / "external" / name))).resolve()
        expected = specification["providers"].get(name, {})
        bundled_source = bool(inputs and path.is_relative_to(inputs))
        revision = manifest.get("sources", {}).get(expected.get("path"), {}).get("commit") if bundled_source else None
        dirty = False
        if not bundled_source and (path / ".git").exists():
            revision = subprocess.check_output(["git", "-C", str(path), "rev-parse", "HEAD"], text=True).strip()
            dirty = bool(subprocess.check_output(["git", "-C", str(path), "status", "--porcelain", "--untracked-files=no"], text=True).strip())
        if path.is_dir() and not revision:
            raise ValueError("Cannot establish source identity for " + name + ": " + str(path))
        result[name] = {"variable": variable, "path": str(path), "revision": revision,
                        "selection": "verified-bundle" if bundled_source else "checkout",
                        "available": path.is_dir(), "dirty": dirty,
                        "source_archives": manifest.get("source_archives", []) if bundled_source else [],
                        "license_files": [str(p) for p in (path / "LICENSE", path / "LICENSING.md", path / "PROVENANCE.md") if p.is_file()]}
    nested = {
        "gc-dsp-core": Path(result["gc-wii-core"]["path"]) / "dsp_lle",
        "recompcore-xxhash": Path(result["recompcore"]["path"]) / "Externals/xxhash/xxHash",
    }
    for name, path in nested.items():
        path = path.resolve()
        bundled_source = bool(inputs and path.is_relative_to(inputs))
        expected = specification["providers"].get(name, {})
        revision = manifest.get("sources", {}).get(expected.get("path"), {}).get("commit") if bundled_source else None
        dirty = False
        if not bundled_source and (path / ".git").exists():
            revision = subprocess.check_output(["git", "-C", str(path), "rev-parse", "HEAD"], text=True).strip()
            dirty = bool(subprocess.check_output(["git", "-C", str(path), "status", "--porcelain", "--untracked-files=no"], text=True).strip())
        if path.is_dir() and not revision:
            raise ValueError("Cannot establish source identity for " + name + ": " + str(path))
        result[name] = {"variable": None, "path": str(path), "revision": revision,
                        "selection": "verified-bundle" if bundled_source else "checkout",
                        "available": path.is_dir(), "dirty": dirty,
                        "source_archives": manifest.get("source_archives", []) if bundled_source else [],
                        "license_files": [str(p) for p in (path / "LICENSE", path / "licenses/wiillr-tools-COPYING") if p.is_file()]}
    # Source-directory overrides select locations, not different release code.
    # Keep development overrides explicit and visible; player builds must use
    # the declared sources, including providers supplied by offline bundles.
    development = overrides.get("WIILLR_DEVELOPMENT", "OFF").upper() in ("1", "ON", "TRUE", "YES")
    # A development upgrade can exercise a new function emitter while
    # retaining the original page provider and its generated ABI. Identify
    # that checkout too. Released players use the pinned PowerPC source.
    variable = "WIILLR_FUNCTION_SOURCE_DIR"
    if game and variable in overrides:
        path = Path(overrides[variable]).resolve()
        if path != Path(result["powerpc-recomp-core"]["path"]):
            if not development or not (path / ".git").exists():
                raise ValueError("An independent function provider needs a development checkout")
            revision = subprocess.check_output(["git", "-C", str(path), "rev-parse", "HEAD"], text=True).strip()
            dirty = bool(subprocess.check_output(["git", "-C", str(path), "status", "--porcelain"], text=True).strip())
            result["powerpc-functions"] = {
                "variable": variable, "path": str(path), "revision": revision,
                "selection": "development", "available": path.is_dir(), "dirty": dirty,
                "source_archives": [], "license_files": [str(path / "LICENSE")]}
    for name, expected in specification["providers"].items():
        selected = result[name]
        if selected["available"] and selected["revision"] != expected["revision"]:
            message = (f"Source provider {name} is {selected['revision']}; "
                       f"the engine declares {expected['revision']}")
            if not development:
                raise ValueError(message)
            print("Development override: " + message, file=sys.stderr, flush=True)
    return result

def cmake_definitions(providers: dict) -> list[str]:
    return [item["variable"] + "=" + Path(item["path"]).as_posix() for item in providers.values() if item["variable"]]

def resolve_consumer(product: dict, cache: Path | None = None) -> dict:
    """Only record title providers actually composed by this consumer."""
    if not product.get("product_file"):
        return {}
    root = Path(product["product_file"]).parent
    result = {}
    for provider in product.get("source_providers", []):
        if not re.fullmatch('[A-Za-z0-9][A-Za-z0-9_-]*',provider.get('name','')):
            raise ValueError('Invalid title provider name')
        if provider.get('cmake_variable') and not re.fullmatch('[A-Z][A-Z0-9_]*',provider['cmake_variable']):
            raise ValueError('Invalid title provider CMake variable')
        relative = Path(provider["path"])
        path = (root / relative).resolve()
        if relative.is_absolute() or ".." in relative.parts or not path.is_relative_to(root):
            raise ValueError("Title provider escapes its consumer")
        if provider.get('checkout')=='source':
            if cache is None:raise ValueError('The engine entry must provide a source cache')
            revision=provider.get('revision','');repository=provider.get('repository','')
            if not re.fullmatch('[0-9a-f]{40}',revision) or not repository.startswith('https://github.com/'):
                raise ValueError('Source provider needs an exact HTTPS revision')
            path=cache/provider['name']/revision
            import maintainer_tools
            from source_checkout import checkout_exact
            checkout_exact(path,repository,revision)
        if not (path / ".git").exists():
            raise ValueError("Initialize the pinned title provider: " + provider["name"])
        revision = subprocess.check_output(["git", "-C", str(path), "rev-parse", "HEAD"], text=True).strip()
        dirty = bool(subprocess.check_output(["git", "-C", str(path), "status", "--porcelain", "--untracked-files=no"], text=True).strip())
        result["title:" + provider["name"]] = {
            "variable": provider.get('cmake_variable'), "path": str(path), "revision": revision,
            "repository": provider["repository"], "selection": "consumer-provider",
            "available": True, "dirty": dirty, "source_archives": [],
            "license_files": [str(p) for p in (path / "LICENSE", path / "LICENSING.md", path / "PROVENANCE.md") if p.is_file()]}
    return result

def verify_cache(cache: Path, providers: dict) -> None:
    if not providers:
        return
    values = {}
    for line in cache.read_text().splitlines():
        if not line.startswith(("#", "//")) and ":" in line and "=" in line:
            key, value = line.split("=", 1)
            values[key.split(":", 1)[0]] = value
    for name, item in providers.items():
        if not item["variable"]:
            continue
        if Path(values.get(item["variable"], "")).resolve() != Path(item["path"]):
            raise ValueError("Configured source provider differs: " + name)
