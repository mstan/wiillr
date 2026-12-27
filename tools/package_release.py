#!/usr/bin/env python3
"""Package explicit native build outputs. No game/system data is discovered.

Build metadata lives in build-products.json beside the build: dependency_dirs,
assets, licenses_dir, readme, source_archives and source_readme are explicit
paths. Relative paths are resolved against the build directory. The inputs
directory is only searched at its bin/lib children; it is never inventoried.
Original implementation: GPL-3.0-or-later, see ../LICENSE.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
import zipfile
from urllib.parse import urlsplit

sys.path.insert(0, str(Path(__file__).resolve().parent))
from product import load as load_product, pipeline_target
import maintainer_tools
import release_policy
from artifact_closure import (WINDOWS_SYSTEM, ELF_SYSTEM, ReleaseError, require,
    sha, stream_sha, run, tool, regular, copy_file, copy_tree, lookup, PE,
    system_dll, windows_closure, elf_info, linux_closure, macho_closure)
import collect_licenses

LISTENER_MARKERS=(b'wiillr loopback control port=',b'control transport failed')


def members(root: Path, *, path_policy=None) -> dict[str, dict]:
    require(getattr(release_policy,'PAYLOAD_POLICY_VERSION',0)>=3,
            'Release packaging requires the shared local-path payload policy')
    return {name:{'bytes':(root/name).stat().st_size,'sha256':digest}
            for name,digest in release_policy.payload(root,path_policy=path_policy).items()}


def require_player_build(products: dict, build: Path, executable: Path | None, *, purpose='release') -> None:
    configuration=products.get('release_configuration',{})
    require(configuration.get('build_type')=='Release','Release packaging requires a Release build')
    if purpose=='release':
        require(all(configuration.get(name) is False for name in ('development','diagnostic_rings','cost_ring')),
                'Development and diagnostic builds cannot be released')
    legacy_controls=configuration.get('review_controls',False) or configuration.get('build_kind')=='private-review'
    require(not legacy_controls or configuration.get('development') is True,
            'TCP controls require a development build, including private reviews')
    cache=build/'cpu/CMakeCache.txt'
    require(cache.is_file() and sha(cache)==configuration.get('cpu_cache_sha256'),
            'Build configuration changed after compilation')
    if executable is not None:
        require(executable.is_file() and sha(executable)==products.get('native_sha256'),
                'Native executable differs from the recorded player build')
        # Match only concrete listener literals, never original game bytes.
        payload=executable.read_bytes()
        listener=any(marker in payload for marker in LISTENER_MARKERS)
        require(not listener or configuration.get('development') is True,
                'TCP controls require a development build, including private reviews')
        require(purpose!='release' or not listener,
                'Release executable contains the private control listener')


def source_revision(root: Path) -> str:
    return subprocess.check_output(['git', '-C', str(root), 'rev-parse', 'HEAD'],
                                   text=True, encoding='utf-8').strip()


def source_repository(root: Path) -> str:
    url = subprocess.check_output(['git','-C',str(root),'remote','get-url','origin'],encoding='utf-8').strip()
    if url.startswith('git@'):
        host, path = url[4:].split(':',1); url = 'https://' + host + '/' + path
    parsed = urlsplit(url)
    require(bool(parsed.hostname and parsed.scheme in {'https','ssh'}), 'A public source repository URL is required')
    return 'https://' + parsed.hostname + parsed.path.removesuffix('.git')


def package_provenance(products: dict, repo: Path, engine: Path,
                       compiled_engine: str | None, documentation: str | None, *, purpose='release', sources=None) -> dict:
    compiled = products.get('engine', {}).get('source_revision') or compiled_engine
    require(bool(compiled and re.fullmatch(r'[0-9a-f]{40}', compiled)),
            'Legacy build receipt needs --compiled-engine-revision; no compilation is needed')
    if compiled_engine:
        require(compiled == compiled_engine, 'Compiled engine override differs from the build receipt')
    sources=sources or {name:release_policy.source_identity(path,detached=name!='title',purpose=purpose)
        for name,path in (('title',repo),('engine',engine))}
    compiled_on_default=subprocess.run(['git','-C',str(engine),'merge-base','--is-ancestor',compiled,
        sources['engine']['default_revision']],stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode==0
    if purpose=='release':require(compiled_on_default,'Compiled engine is not on default history')
    doc = documentation or source_revision(repo)
    require(bool(re.fullmatch(r'[0-9a-f]{40}', doc)), 'Documentation needs an exact source revision')
    require(subprocess.check_output(['git','-C',str(repo),'rev-parse',doc+'^{tree}'],text=True).strip() ==
            subprocess.check_output(['git','-C',str(repo),'rev-parse','HEAD^{tree}'],text=True).strip(),
            'Documentation revision differs from the selected source tree')
    compiled_title = products.get('consumer', {}).get('source_revision')
    if compiled_title:
        subprocess.run(['git','-C',str(repo),'merge-base','--is-ancestor',compiled_title,doc],check=True)
    compiled_title_on_default=bool(compiled_title) and subprocess.run(['git','-C',str(repo),'merge-base',
        '--is-ancestor',compiled_title,sources['title']['default_revision']],
        stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL).returncode==0
    return {'purpose':purpose,'publishable':purpose=='release','packaging_sources':sources,
            'compiled': {'title': compiled_title, 'engine': compiled,
                         'engine_on_default_history':compiled_on_default,'title_on_default_history':compiled_title_on_default,
                         'providers': {name: item['revision'] for name,item in products.get('providers',{}).items()},
                         'executable_sha256': products.get('native_sha256'),
                         'configuration': products['release_configuration']},
            'documentation': {'repository': source_repository(repo), 'commit': doc},
            'packaging': {'repository': source_repository(engine), 'commit': source_revision(engine)}}


def archive(stage: Path, output: Path, platform: str, *, path_policy=None) -> dict:
    expected = members(stage,path_policy=path_policy)
    require(expected, "Package is empty")
    epoch = max(315532800, int(os.environ.get("SOURCE_DATE_EPOCH", "946684800")))
    partial = output.with_name(output.name + ".part")
    require(not partial.exists(), f"A previous partial archive needs inspection: {partial}")
    prefix = stage.name + "/"
    if platform == "linux":
        with partial.open("xb") as raw, gzip.GzipFile(filename="", mode="wb", fileobj=raw, mtime=0) as gz, tarfile.open(fileobj=gz, mode="w", format=tarfile.PAX_FORMAT) as tf:
            for name in expected:
                p = stage / name; info = tf.gettarinfo(str(p), prefix + name)
                info.uid = info.gid = 0; info.uname = info.gname = ""; info.mtime = epoch
                info.mode = 0o755 if p.stat().st_mode & stat.S_IXUSR else 0o644
                with p.open("rb") as f:
                    tf.addfile(info, f)
        with tarfile.open(partial, "r:gz") as tf:
            found = {i.name: i for i in tf.getmembers()}
            require(set(found) == {prefix + n for n in expected}, "Tar member set differs")
            for name, e in expected.items():
                info = found[prefix + name]; require(info.isfile(), f"Invalid tar member: {name}")
                with tf.extractfile(info) as f:
                    require(stream_sha(f) == e["sha256"], f"Tar content differs: {name}")
    else:
        with zipfile.ZipFile(partial, "x", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
            for name in expected:
                p = stage / name; info = zipfile.ZipInfo(prefix + name, time.gmtime(epoch)[:6])
                info.create_system = 3; info.compress_type = zipfile.ZIP_DEFLATED
                info.external_attr = (stat.S_IFREG | (0o755 if p.stat().st_mode & stat.S_IXUSR else 0o644)) << 16
                with p.open("rb") as source, z.open(info, "w", force_zip64=True) as dest:
                    shutil.copyfileobj(source, dest, 1024 * 1024)
        with zipfile.ZipFile(partial) as z:
            require(len(z.namelist()) == len(expected) and set(z.namelist()) == {prefix + n for n in expected}, "ZIP member set differs")
            for name, e in expected.items():
                with z.open(prefix + name) as f:
                    require(stream_sha(f) == e["sha256"], f"ZIP content differs: {name}")
    require(members(stage,path_policy=path_policy) == expected, "Staging files changed during packaging")
    os.replace(partial, output)
    return {"archive": output.name, "sha256": sha(output), "bytes": output.stat().st_size, "files": expected}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--product", required=True)
    parser.add_argument("--version", required=True)
    parser.add_argument("--repo", type=Path)
    for name in ("build-dir", "output-dir"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--inputs-dir", type=Path)
    host = {"win32": "windows", "linux": "linux", "darwin": "macos"}.get(sys.platform)
    parser.add_argument("--platform", choices=("windows", "linux", "macos"), default=host)
    parser.add_argument("--arch", choices=("x86_64", "arm64", "universal"), required=True)
    parser.add_argument("--native-exe", type=Path)
    parser.add_argument("--gx-library", type=Path)
    parser.add_argument("--product-file", type=Path, help="Consumer-owned product.json")
    parser.add_argument('--compiled-engine-revision', help='Exact engine source revision for an older build receipt')
    parser.add_argument('--documentation-revision', help='Exact documentation commit; its tree must match --repo')
    parser.add_argument('--purpose', choices=('release','review'), default='release')
    args = parser.parse_args(argv)
    product = load_product(args.product_file, args.product)
    require(args.platform is not None, "Supply --platform for this packaging host")
    require(re.fullmatch(r"[0-9A-Za-z][0-9A-Za-z.+_-]*", args.version), "Invalid release version")
    repo = (args.repo or (args.product_file.parent if args.product_file else Path(__file__).resolve().parents[1])).resolve()
    engine = Path(__file__).resolve().parents[1]
    sources={name:release_policy.source_identity(path,detached=name!='title',purpose=args.purpose)
        for name,path in (('title',repo),('engine',engine))}
    build = args.build_dir.resolve(); output = args.output_dir.resolve()
    require(args.arch != "universal" or args.platform == "macos", "Universal packaging is macOS-only")
    inputs = args.inputs_dir.resolve() if args.inputs_dir else None
    metadata = build / "build-products.json"
    require(metadata.is_file(), f"Missing explicit build metadata: {metadata}")
    products = json.loads(metadata.read_text(encoding="utf-8"))
    if args.product!='wiillr':require(args.native_exe is not None,'Game packaging needs its native executable')
    require_player_build(products,build,args.native_exe,purpose=args.purpose)
    provenance = package_provenance(products,repo,engine,args.compiled_engine_revision,args.documentation_revision,
        purpose=args.purpose,sources=sources)
    def path(value):
        p = Path(value); return p.resolve() if p.is_absolute() else (build / p).resolve()
    require(getattr(release_policy,'PAYLOAD_POLICY_VERSION',0)>=3,
            'Release packaging requires the shared local-path payload policy')
    sources=[repo,engine,*[path(value) for value in products.get('source_roots',[])]]
    sources.extend(path(row['path']) for row in products.get('providers',{}).values() if row.get('path'))
    path_policy=release_policy.local_paths(source_roots=sources,
        build_roots=[build,output,*[path(value) for value in products.get('build_roots',[])]])
    dirs = [path(p) for p in products.get("dependency_dirs", [])]
    dirs += [build / "bin"]
    if inputs:
        dirs += [inputs / "bin", inputs / "lib"]
    game = args.product != "wiillr"
    if game:
        require(inputs is not None, "Game packaging requires --inputs-dir")
        require(args.native_exe and args.gx_library, "Game packaging needs --native-exe and --gx-library")
        regular(args.native_exe); regular(args.gx_library)
        dirs[:0] = [args.native_exe.resolve().parent, args.gx_library.resolve().parent]
    product_doc = repo / "docs" / (args.product + ".md" if game else "developer-tools.md")
    readme = product_doc if product_doc.is_file() else path(products["readme"]) if products.get("readme") else repo / "README.md"
    require(not game or product_doc.is_file() or products.get("readme"), "Game packaging needs its product-specific readme")
    licenses = path(products.get("licenses_dir", "bin/LICENSES"))
    require(licenses.is_dir(), "Missing prepared runtime licenses_dir in build-products.json")
    output.mkdir(parents=True, exist_ok=True)
    suffix = ".tar.gz" if args.platform == "linux" else ".zip"
    artifact = output / f"{product["archive_prefix"]}-{args.platform}-{args.arch}-v{args.version}{'.review' if args.purpose=='review' else ''}{suffix}"
    with tempfile.TemporaryDirectory(prefix=f".{args.product}-stage-", dir=output) as scratch:
        title = product["name"]
        stage = Path(scratch) / title
        app = stage / (title + ".app")
        if game:
            runtime = app / "Contents/MacOS" if args.platform == "macos" else stage
            # SDL's Cocoa base path is NSBundle.resourcePath for bundled apps.
            # The executable and loader-visible package resources have separate homes.
            resources = app / "Contents/Resources" if args.platform == "macos" else runtime
            runtime.mkdir(parents=True)
            resources.mkdir(parents=True, exist_ok=True)
            name = title + (".exe" if args.platform == "windows" else "")
            exe = copy_file(args.native_exe, runtime / name)
            gx = copy_file(args.gx_library, resources / args.gx_library.name)
            project_payloads = {exe.relative_to(stage).as_posix(), gx.relative_to(stage).as_posix()}
            program_roles = {exe.relative_to(stage).as_posix(): "native", gx.relative_to(stage).as_posix(): "gx"}
            assets = path(products.get("assets", "bin/assets")); copy_tree(assets, resources / "assets")
            recipes = products.get("pipeline_cache")
            require(("pipeline_manifest" in product) == (recipes is not None),
                    "Recipe declaration changed since build")
            if recipes is not None:
                seed = build / "bin" / "initial_pipeline_cache.db"
                require(recipes["target"] == pipeline_target(product)
                        and recipes["manifest_sha256"] == sha(Path(product["pipeline_manifest"]))
                        and recipes["renderer_sha256"] == sha(gx)
                        and not seed.is_symlink() and seed.is_file() and recipes["sha256"] == sha(seed),
                        "Prepared pipeline cache does not match the title and renderer")
                copy_file(seed, resources / seed.name)
            payload = dict(product["package"])
            require(set(payload)-{"DisableHomeMenu"} in ({"Nand", "Boot", "Uid", "Gid", "Ios"}, {"Import", "Boot", "Uid", "Gid", "Ios"}), "Invalid consumer package fields")
            menu = "Nand" in payload and str(payload["Boot"]).startswith("title/00000001/00000002/")
            payload.setdefault("DisableHomeMenu", 0 if menu else 1)
            require(type(payload["DisableHomeMenu"]) is int and payload["DisableHomeMenu"] in (0, 1), "DisableHomeMenu must be 0 or 1")
            require(all("\n" not in str(v) and "\r" not in str(v) for v in payload.values()), "Invalid consumer package value")
            config = f"[Game]\nName={title}\n" + "".join(f"{k}={v}\n" for k,v in payload.items()) + f"Graphics={gx.name}\nDspRom=hle\nDspCoef=hle\n"
            (resources / "game.ini").write_text(config, encoding="utf-8")
            seeds = [exe, gx]
            companions = [path(p) for p in products.get("runtime_libraries", [])]
            if args.platform == "windows":
                require({"dxcompiler.dll", "dxil.dll"}.issubset({p.name.lower() for p in companions}),
                        "The Dawn Windows provider needs explicit runtime_libraries for dxcompiler.dll and dxil.dll")
            companion_dir = runtime if args.platform == "windows" else (app / "Contents/Frameworks" if args.platform == "macos" else stage / "lib")
            for companion in companions:
                seeds.append(copy_file(companion, companion_dir / companion.name))
            if args.platform != "windows":
                exe.chmod(0o755)
            if args.platform == "macos":
                import plistlib
                plist = {"CFBundleName": title, "CFBundleDisplayName": title, "CFBundleExecutable": name, "CFBundleIdentifier": "org.retroportingtoolkit." + args.product, "CFBundlePackageType": "APPL", "CFBundleShortVersionString": args.version, "CFBundleVersion": args.version, "NSHighResolutionCapable": True}
                (app / "Contents/Info.plist").write_bytes(plistlib.dumps(plist, sort_keys=True))
        else:
            module_path = repo / "tools/developer_bundle.py"
            spec = importlib.util.spec_from_file_location("wiillr_developer_bundle", module_path)
            require(spec and spec.loader, "Missing developer bundle helper")
            module = importlib.util.module_from_spec(spec); spec.loader.exec_module(module)
            staged = module.stage_developer_bundle(repo, build, stage, args.version)
            required_tools = {name + (".exe" if args.platform == "windows" else "") for name in module.NATIVE_TOOLS}
            require(required_tools.issubset({Path(p).name for p in staged}),
                    "A wiillr release requires all four built native tools: " + ", ".join(sorted(required_tools)))
            seeds = []
            for p in map(Path, staged):
                if p.is_file():
                    with p.open("rb") as f:
                        magic = f.read(4)
                    if magic in (b"\x7fELF", b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca"):
                        seeds.append(p)
            if args.platform == "windows":
                seeds = [Path(p) for p in staged if Path(p).suffix.lower() in (".exe", ".dll")]
            runtime = stage / "bin"
            project_payloads = {p.relative_to(stage).as_posix() for p in seeds}
            program_roles = {name: "tool" for name in project_payloads}
        copy_file(readme, stage / "README.md"); copy_tree(licenses, stage / "LICENSES")
        # Product READMEs use the same relative links as their source docs.
        for document in sorted((repo / "docs").glob("*.md")):
            copy_file(document, stage / document.name)
        if (repo / "docs/images").is_dir():
            copy_tree(repo / "docs/images", stage / "images")
        for value in products.get("source_archives", []):
            source = path(value); require(source.name.endswith((".tar.gz", ".zip")), "Expected an audited source archive")
            copy_file(source, stage / "source" / source.name)
        if products.get("source_readme"):
            copy_file(path(products["source_readme"]), stage / "source/README.txt")
        if args.platform == "windows":
            closure = windows_closure(seeds, runtime, dirs, args.arch)
        elif args.platform == "linux":
            library = stage / "lib"; library.mkdir(exist_ok=True)
            closure = linux_closure(seeds, library, dirs, args.arch)
        else:
            library = app / "Contents/Frameworks" if game else stage / "lib"
            library.mkdir(parents=True, exist_ok=True)
            closure = macho_closure(seeds, library, dirs, args.arch)
            if game:
                run([tool("codesign"), "--force", "--deep", "--sign", "-", str(app)])
                run([tool("codesign"), "--verify", "--deep", "--strict", str(app)])
        notices = collect_licenses.collect(stage=stage,engine=engine,title=repo,products=products,
            project_files=project_payloads,provenance=provenance,build_dir=build,program_roles=program_roles)
        (stage/'PACKAGE-RECEIPT.json').write_text(json.dumps(provenance,indent=2)+'\n',encoding='utf-8')
        collect_licenses.verify(stage,notices)
        report = archive(stage, artifact, args.platform,path_policy=path_policy)
        report['source_identity'] = provenance
        report.update(product=args.product, version=args.version, platform=args.platform, arch=args.arch, dependency_closure=closure)
        artifact.with_name(artifact.name + ".manifest.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({key: report[key] for key in ("archive", "sha256", "bytes", "dependency_closure")}))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ReleaseError, OSError, ValueError, KeyError) as error:
        print(f"package_release: {error}", file=sys.stderr)
        raise SystemExit(1)
