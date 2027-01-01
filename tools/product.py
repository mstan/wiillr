# SPDX-License-Identifier: GPL-3.0-or-later
"""Consumer-owned product policy; the engine only supplies developer tools."""
from __future__ import annotations
import sys
from pathlib import Path
import re
import subprocess

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'external/shared-cores/recomp-platform-core'))
from recomp_project import project_file, read_manifest


def read_product(path):
    return read_manifest(path, format="json")


def load(path: Path | None, product: str) -> dict:
    if product == "wiillr" and path is None:
        return {"engine_product": "wiillr", "name": "wiillr", "archive_prefix": "wiillr"}
    if path is None:
        raise ValueError("Application builds require a consumer --product-file")
    path = path.resolve(strict=True)
    value = read_product(path)
    if value.get("engine_product") != product:
        raise ValueError("Product description belongs to another consumer")
    for key in ("engine_product", "archive_prefix"):
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_-]*", value.get(key, "")):
            raise ValueError("Invalid consumer " + key)
    if (not value.get("name") or not value["name"].rstrip(" .") or
            value["name"] in (".", "..") or any(c in value["name"] for c in '/\\\r\n\0<>:"|?*')):
        raise ValueError("Invalid consumer name")
    keys = ["cmake", "readme"]
    if value.get("cover"):
        keys.append("cover")
    if "pipeline_manifest" in value:
        pipeline_target(value)
        keys.append("pipeline_manifest")
    for key in keys:
        relative = Path(value[key])
        if relative.is_absolute() or ".." in relative.parts:
            raise ValueError("Consumer path escapes product root: " + key)
        value[key] = str(project_file(path.parent, relative).resolve(strict=True))
    value["product_file"] = str(path)
    if (path.parent / ".git").exists():
        value["source_revision"] = subprocess.check_output(
            ["git", "-C", str(path.parent), "rev-parse", "HEAD"], text=True).strip()
    return value


def pipeline_target(product: dict) -> dict:
    """Identify the original disc for portable preparation data only."""
    disc = product.get("original", {}).get("disc", {})
    if (product["package"].get("Import") != "disc" or
            not re.fullmatch("[A-Z0-9]{6}", disc.get("id", "")) or
            type(disc.get("revision")) is not int or not 0 <= disc["revision"] <= 255 or
            not re.fullmatch("[0-9a-f]{64}", product["original"].get("disc_sha256", ""))):
        raise ValueError("Pipeline recipes require the original disc ID, revision and SHA-256")
    return {"disc_id": disc["id"], "revision": disc["revision"], "disc_sha256": product["original"]["disc_sha256"]}
