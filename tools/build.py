#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Build a native product from original files and pinned public source."""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path, PureWindowsPath
import platform
import re
import tempfile
import urllib.request
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(Path(__file__).resolve().parent))
from product import load as load_product, pipeline_target
from provider_provenance import resolve as resolve_providers, resolve_consumer, cmake_definitions, verify_cache
TOOLS = ("wiillr-discover", "wiillr-starlet-discover", "wiillr-nand-setup", "dolrecomp", "wiillr-disc-image")


def digest(path: Path) -> str:
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(chunk)
    return value.hexdigest()


def launcher_cover(product: dict, build: Path) -> Path | None:
    """Resolve local artwork or a content-pinned cover during the developer build."""
    if product.get("cover"):
        return Path(product["cover"])
    url = product.get("cover_url")
    if not url:
        return None
    sha = product.get("cover_sha256", "")
    if not url.startswith("https://") or len(sha) != 64 or any(c not in "0123456789abcdef" for c in sha):
        raise ValueError("Launcher artwork requires an HTTPS URL and SHA-256 digest")
    target = build / "launcher-art" / (sha + ".png")
    if target.is_file() and digest(target) == sha:
        return target
    target.parent.mkdir(parents=True, exist_ok=True)
    try:
        with urllib.request.urlopen(url) as response:
            data = response.read(8 * 1024 * 1024 + 1)
    except OSError as error:
        print(f"Optional launcher cover unavailable ({error}). Using the local artwork gallery.", file=sys.stderr)
        return None
    if (len(data) > 8 * 1024 * 1024 or not data.startswith(b"\x89PNG\r\n\x1a\n") or
            hashlib.sha256(data).hexdigest() != sha):
        raise ValueError("Launcher cover does not match the declared PNG")
    target.write_bytes(data)
    return target


def below(root: Path, value: str) -> Path:
    # Historical catalog receipts use Windows separators. The receipt bytes
    # stay immutable; only path resolution is normalized on other hosts.
    relative = Path(value.replace("\\", "/"))
    if relative.anchor or PureWindowsPath(value).drive or not value or ".." in relative.parts:
        raise ValueError(f"Invalid input path: {value}")
    path = (root / relative).resolve(strict=True)
    if not path.is_relative_to(root):
        raise ValueError(f"Input escapes its bundle: {value}")
    return path


def verify_inputs(inputs: Path | None, game: bool, catalog_spec: dict | None = None,
                  recipe_target: dict | None = None) -> dict:
    if inputs is None:
        if game:
            raise ValueError("Game builds require --source with the original image, or --inputs-dir with verified generated inputs")
        return {}
    specification = json.loads((ROOT / "tools/build-inputs.json").read_text())
    manifest_path = inputs / specification["private_input_manifest"]
    if not manifest_path.is_file():
        raise ValueError("Expected a build-input bundle containing inputs.json. Import NAND/system files in the Wii Menu launcher; see docs/building.md for developer inputs.")
    manifest = json.loads(manifest_path.read_text())
    if manifest.get("schema") != 1 or not isinstance(manifest.get("files"), dict) or not manifest["files"]:
        raise ValueError("Expected inputs.json schema 1 with a nonempty files/SHA-256 map")
    total = len(manifest["files"])
    print(f"Checking {total:,} build-input files...", flush=True)
    for index, (name, expected) in enumerate(manifest["files"].items(), 1):
        if not isinstance(expected, str) or len(expected) != 64 or digest(below(inputs, name)) != expected:
            raise ValueError(f"Changed build input: {name}")
        if index % 1000 == 0:
            print(f"  Checked {index:,}/{total:,} files", flush=True)
    if game:
        for name in ("recompcore", "recompcore-xxhash", "bluewake"):
            provider = specification["providers"][name]
            recorded = manifest.get("sources", {}).get(provider["path"], {}).get("commit")
            if recorded != provider["revision"]:
                raise ValueError("Source provider revision differs: " + provider["path"])
        recipe=manifest.get('recipe',{})
        if recipe_target is not None:
            # write_program_table already binds the complete disc descriptor,
            # revision and extracted DOL to this receipt and generated catalog.
            # A compressed container digest is not the canonical ISO digest.
            source = recipe.get("input", {})
            if recipe.get("name") != "original-programs-v2":
                raise ValueError("Portable recipes require the original program receipt")
            if (Path(source.get("path", "")).suffix.lower() == ".iso" and
                    source.get("sha256") != recipe_target["disc_sha256"]):
                raise ValueError("Prepared graphics target differs from the source ISO")
        if recipe.get('name') in ('original-channel-v1','original-programs-v2'):
            originals=recipe.get('originals',[recipe.get('original',{})])
            if not originals or any(not isinstance(row.get('boot_sha256'),str) for row in originals):
                raise ValueError('Missing original boot identity')
            catalog_spec=manifest.get('catalog')
        else:
            catalog_spec = catalog_spec or specification.get("catalog")
        if not catalog_spec:
            raise ValueError("The consumer must supply its qualified catalog identity")
        receipt = below(inputs, catalog_spec["path"] + "/prepared.json")
        if digest(receipt) != catalog_spec["prepared_sha256"]:
            raise ValueError("The supplied catalog is not the qualified original-code catalog")
        catalog = json.loads(receipt.read_text())
        if catalog.get("cpu") != "broadway" or catalog.get("pc_namespaces") != "preserved":
            raise ValueError("Catalog CPU/PC namespace contract differs")
        if catalog.get('native_instruction_counters')!=1:
            raise ValueError('This original-code cache predates instruction accounting; use the original input with --source')
        generated = catalog.get("generated", {})
        if not generated:
            raise ValueError("Catalog receipt lacks generated-source identities")
        for name, expected in generated.items():
            if digest(below(receipt.parent, name)) != expected:
                raise ValueError(f"Changed catalog source: {name}")
        for name in ("recompcore", "bluewake"):
            if not (inputs / specification["providers"][name]["path"]).is_dir():
                raise ValueError(f"Missing pinned source provider: {name}")
    return {"manifest_sha256": digest(manifest_path), "files": len(manifest["files"]),
            "source_archives": [str(below(inputs, value)) for value in manifest.get("source_archives", [])],
            "source_readme": str(below(inputs, manifest["source_readme"])) if manifest.get("source_readme") else None}


def windows_gpu_environment(arch: str) -> tuple[dict[str, str], list[str]]:
    if arch!='x86_64':raise ValueError('Use a native MinGW-w64 host for this Windows target')
    import maintainer_tools
    from native_toolchain import select
    return select(os.environ)



def run(argv: list[str], environment: dict[str, str] | None = None) -> None:
    if argv[0] == "cmake":
        selection = environment if environment is not None else os.environ
        program = shutil.which(selection.get("CMAKE", "cmake"), path=selection.get("PATH"))
        if program is None:
            raise ValueError("CMake was not found; install CMake 3.25 or newer")
        argv = [str(Path(program).resolve()), *argv[1:]]
    print("+ " + subprocess.list2cmdline(argv), flush=True)
    subprocess.run(argv, check=True, env=environment)


def architecture(value: str | None) -> str:
    value = (value or platform.machine()).lower()
    aliases = {"amd64": "x86_64", "x64": "x86_64", "aarch64": "arm64"}
    value = aliases.get(value, value)
    if value not in ("x86_64", "arm64", "universal"):
        raise ValueError("--arch must be x86_64, arm64 or universal")
    if value == "universal" and sys.platform != "darwin":
        raise ValueError("Universal binaries require macOS")
    if sys.platform != "darwin" and value != aliases.get(platform.machine().lower(), platform.machine().lower()):
        raise ValueError("Use a native host matching --arch; cross-compilation is not configured")
    return value


def copy_product(source: Path, destination: Path) -> None:
    if source.resolve() != destination.resolve():
        shutil.copy2(source, destination)


def prepare_pipelines(product, products, core, graphics, binary, metadata):
    """Own only a generated resource in the build. Never touch a profile."""
    output = binary / "initial_pipeline_cache.db"
    if output.is_symlink() or (output.exists() and not output.is_file()):
        raise ValueError("Expected a regular generated pipeline seed")
    if output.exists():
        prior = json.loads(metadata.read_text(encoding="utf-8")) if metadata.is_file() else {}
        if prior.get("pipeline_cache", {}).get("sha256") != digest(output):
            raise ValueError("Unrecognized initial_pipeline_cache.db in the build output")
    if "pipeline_manifest" not in product:
        output.unlink(missing_ok=True)
        return
    # Honor the same selected core used to configure and link this renderer.
    sys.path.insert(0, str(core / "tools"))
    try:
        from pipeline_recipes import compile_seed
    finally:
        sys.path.pop(0)
    report = compile_seed(Path(product["pipeline_manifest"]), output,
                          target=pipeline_target(product),
                          renderer=graphics / "gcnllr-services/renderer-recipe-abi.json")
    report["renderer_sha256"] = digest(Path(products["gx_library"]))
    products["pipeline_cache"] = report
    print(f"Prepared {report['rows']} {report['variant']} graphics recipes", flush=True)


def find_tool(build: Path, name: str, extension: str) -> Path:
    # Explicit target locations, never a recursive build-tree search.
    candidates = (build.parent / "bin" / (name + extension), build / "bin" / (name + extension), build / "powerpc" / (name + extension),
                  build / (name + extension), build / "Release" / (name + extension))
    for candidate in candidates:
        if candidate.is_file():
            return candidate
    raise ValueError(f"CMake did not produce target {name}")


def compiler_runtime_directories(build: Path) -> list[str]:
    export = build / "release-runtime-directories.txt"
    if not export.is_file():
        raise ValueError("CMake compiler runtime directory export is missing: " + str(export))
    return list(dict.fromkeys(str(path.resolve()) for line in export.read_text().splitlines()
                             if line.strip() and (path := Path(line.strip())).is_dir()))



def release_version(value: str) -> str:
    if not re.fullmatch(r"[0-9A-Za-z][0-9A-Za-z.+_-]*", value):
        raise argparse.ArgumentTypeError("Use a package version such as 0.1.0 or 0.1.1-local.1 (letters, digits, . + _ -; no spaces or slashes)")
    return value


def project_version() -> str:
    match = re.search(r"project\s*\(\s*wiillr\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", (ROOT / "CMakeLists.txt").read_text(), re.I)
    if not match:
        raise ValueError("The engine CMake project does not define a package version")
    return match.group(1)


def host_name() -> str:
    try:
        return {"win32": "windows", "linux": "linux", "darwin": "macos"}[sys.platform]
    except KeyError:
        raise ValueError("Build on Windows, Linux or macOS") from None


def input_bundle(value: Path | None, build: Path, expected: str | None) -> Path | None:
    """Accept an extracted bundle or import a checksum-pinned ZIP atomically."""
    if value is None:
        if expected:
            raise ValueError("--inputs-sha256 requires --inputs")
        return None
    source = value.resolve(strict=True)
    if source.is_dir():
        if expected:
            raise ValueError("--inputs-sha256 applies to ZIP archives; directory contents are checked by inputs.json")
        return source
    if source.suffix.lower() != ".zip":
        raise ValueError("--inputs expects an extracted build bundle or ZIP, not NAND/game files")
    specification = json.loads((ROOT / "tools/build-inputs.json").read_text())
    expected = (expected or "").lower()
    if not re.fullmatch(r"[0-9a-f]{64}", expected):
        raise ValueError("Supply the cache archive's --inputs-sha256, or generate from the original with --source")
    if digest(source) != expected:
        raise ValueError("Build-input ZIP checksum differs from this checkout; use its matching bundle or an explicitly verified --inputs-sha256")
    cache = build / "input-cache"
    for ancestor in (cache, *cache.parents):
        if ancestor.exists() and (ancestor.is_symlink() or
                getattr(ancestor.lstat(), "st_file_attributes", 0) & 0x400):
            raise ValueError("Build-input cache must not traverse links or reparse points")
    destination = cache / expected
    marker = destination / ".wiillr-input-archive"
    if destination.exists():
        if marker.is_file() and marker.read_text().strip() == expected:
            return destination
        raise ValueError("An incomplete input cache exists; choose another build directory")
    cache.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location("wiillr_release_inputs", Path(__file__).with_name("release_inputs.py"))
    release_inputs = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(release_inputs)
    print("Importing build-input ZIP into " + str(destination), flush=True)
    with tempfile.TemporaryDirectory(prefix=".import-", dir=cache) as temporary:
        staging = Path(temporary)
        release_inputs.unpack(source, staging, expected)
        (staging / ".wiillr-input-archive").write_text(expected + "\n")
        staging.rename(destination)
    return destination


def preflight(providers: dict, game: bool) -> list[str]:
    missing = []
    for command, label in ((os.environ.get("CMAKE", "cmake"), "CMake 3.25+"), ("ninja", "Ninja")):
        if not shutil.which(command):
            missing.append("Install " + label + " or put its executable on PATH")
    if not any(shutil.which(name) for name in (os.environ.get("CXX", ""), "g++", "clang++", "cl") if name):
        missing.append("Install a C++23 compiler and make it available through CXX/PATH")
    names = ["gc-wii-core", "powerpc-recomp-core", "arm-recomp-core"]
    if game:
        names.append("recomp-ui")
    for name in names:
        source = Path(providers[name]["path"])
        if not (source / "CMakeLists.txt").is_file():
            missing.append("Missing source component " + name + ": initialize its pinned submodule or supply an explicit source checkout")
    return missing


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--product", default="wiillr", help="Build preset (default: developer tools)")
    parser.add_argument("--version", type=release_version, help="Package label (default: consumer version)")
    parser.add_argument("--build-dir", type=Path, help="Working files (default: build/PRODUCT/HOST-ARCH)")
    parser.add_argument("--cache-dir", type=Path, help="Shared source, GPU and compiler cache")
    parser.add_argument("--output-dir", type=Path, help="Archives (default: dist)")
    parser.add_argument("--inputs", "--inputs-dir", dest="inputs_dir", type=Path, help="Verified build-input directory or ZIP; not runtime NAND/game data")
    parser.add_argument("--inputs-sha256", help="Expected SHA-256 for a different trusted build-input ZIP")
    parser.add_argument("--source",type=Path,help="Original Wii disc, channel WAD, BootMii backup or extracted NAND; generate a source catalog")
    parser.add_argument("--common-key",type=Path,help="Your Wii common-key file for an encrypted disc")
    parser.add_argument("--system-backup",type=Path,help="Original BootMii backup for reading the channel decryption key")
    parser.add_argument("--check", action="store_true", help="Check inputs and basic build prerequisites without compiling or packaging")
    parser.add_argument("--configure-only",action="store_true",help="Generate and configure this product without compiling or packaging it")
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--arch")
    parser.add_argument("--no-package", action="store_true")
    parser.add_argument("--cmake-definition", action="append", default=[], metavar="NAME=VALUE",
                        help="Additional CPU build definition supplied by a game consumer")
    parser.add_argument("--product-file", type=Path, help="Consumer-owned product.json")
    args = parser.parse_args(argv)
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    for definition in args.cmake_definition:
        if "=" not in definition or not definition.split("=", 1)[0].replace("_", "").isalnum():
            parser.error("--cmake-definition requires NAME=VALUE")
    product = load_product(args.product_file, args.product)
    args.version=args.version or product.get('version',project_version())
    arch = architecture(args.arch)
    build = (args.build_dir or ROOT / "build" / args.product / (host_name() + "-" + arch)).resolve()
    args.output_dir = (args.output_dir or ROOT / "dist").resolve()
    cache=(args.cache_dir or ROOT/'build/.wiillr-cache').resolve()
    os.environ.setdefault('CCACHE_DIR',str(cache/'compiler'))
    print(f"Product: {args.product}\nPackage version: {args.version}\nBuild directory: {build}\nOutput directory: {args.output_dir}", flush=True)
    game = args.product != "wiillr"
    if args.source:
        if not game or args.inputs_dir:parser.error('--source needs a title product and cannot be combined with --inputs')
        from provider_provenance import PROVIDERS
        for definition in args.cmake_definition:
            name,value=definition.split('=',1)
            if name in PROVIDERS.values():os.environ[name]=value
        from source_inputs import prepare
        definitions=dict(item.split("=",1) for item in args.cmake_definition)
        args.inputs_dir=prepare(product,args.source,args.system_backup,build,args.jobs,args.common_key,
                                development=definitions.get("WIILLR_DEVELOPMENT","OFF"))
    inputs = input_bundle(args.inputs_dir, build, args.inputs_sha256)
    identity = verify_inputs(inputs, game, product.get("catalog"),
                             pipeline_target(product) if "pipeline_manifest" in product else None)
    providers = resolve_providers(ROOT, inputs, game, args.cmake_definition)
    providers.update(resolve_consumer(product,build/'source-providers'))
    missing = preflight(providers, game)
    missing += ["Missing selected source provider " + name + ": " + item["path"] for name, item in providers.items() if not item["available"]]
    if missing:
        raise ValueError("Build setup is incomplete:\n- " + "\n- ".join(missing))
    gpu_environment, gpu_compiler = (windows_gpu_environment(arch) if game and os.name == "nt" else (None, []))
    if args.check:
        print(json.dumps({"product": product, "profile": "hle", "providers": providers}, indent=2), flush=True)
        print("Build inputs and basic prerequisites are ready. CMake will check platform SDK/library packages during configure.", flush=True)
        return 0
    binary = build / "bin"
    binary.mkdir(parents=True, exist_ok=True)
    config = {"product": args.product, "arch": arch, "inputs": str(inputs), "product_file": product.get("product_file"), "providers": providers}
    if args.cmake_definition:
        config["consumer_definitions"] = args.cmake_definition
    marker = build / "build-configuration.json"
    if marker.exists():
        previous = json.loads(marker.read_text())
        previous.pop("version", None)  # Package labels do not affect compiled objects.
        if any(previous.get(key)!=config.get(key) for key in ('product','arch','product_file')):
            raise ValueError("This build directory belongs to a different product or architecture")
        # Inputs and source revisions legitimately change during incremental
        # development. CMake reconfigures their explicit paths below; retain
        # the build tree and update its truthful provenance instead of asking
        # for a clean build after each source or preparation fix.
    marker.write_text(json.dumps(config, indent=2) + "\n")
    common = ["-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release", "-DBUILD_TESTING=OFF",
              *gpu_compiler,
              "-DPython3_EXECUTABLE=" + sys.executable,
              "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY=" + binary.as_posix(),
              "-DCMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE=" + binary.as_posix(),
              "-DCMAKE_LIBRARY_OUTPUT_DIRECTORY=" + binary.as_posix(),
              "-DCMAKE_LIBRARY_OUTPUT_DIRECTORY_RELEASE=" + binary.as_posix()]
    prefix = os.environ.get("CMAKE_PREFIX_PATH")
    if prefix and os.name != "nt":
        prefix = prefix.replace(os.pathsep, ";")
    if inputs:
        sdk = inputs / "sdk" / (platform.system().lower() + "-" + arch)
        if sdk.is_dir():
            prefix = str(sdk) + (";" + prefix if prefix else "")
    if prefix:
        common.append("-DCMAKE_PREFIX_PATH=" + prefix)
    if sys.platform == "darwin":
        common.append("-DCMAKE_OSX_ARCHITECTURES=" + ("x86_64;arm64" if arch == "universal" else arch))
    if game:
        assert inputs is not None
        graphics = cache / (host_name()+'-'+arch) / 'gpu'
        core = Path(providers["gc-wii-core"]["path"])
        import maintainer_tools
        from source_checkout import checkout_exact
        specification=json.loads((ROOT/'tools/build-inputs.json').read_text())
        recompcore_revision=specification['providers']['recompcore']['revision']
        graphics_source=checkout_exact(cache/'source'/recompcore_revision,
            'https://github.com/chrissotraidis/RecompCore.git',recompcore_revision)

        def configure_graphics() -> None:
            windows_sdk = (["-DAURORA_SDL3_PROVIDER=package", "-DCMAKE_DISABLE_FIND_PACKAGE_fmt=TRUE",
                            "-DCMAKE_PREFIX_PATH="]
                           if os.name == "nt" else [])
            graphics_common = [value for value in common
                               if os.name != "nt" or not value.startswith("-DCMAKE_PREFIX_PATH=")]
            run(["cmake", "-S", str(ROOT / "cmake/gpu"), "-B", str(graphics), *graphics_common, *gpu_compiler,
                 *windows_sdk, "-DWIILLR_CORE_SOURCE_DIR=" + core.as_posix(),
                 "-DWIILLR_INPUT_SOURCE_DIR=" + Path(providers["recomp-input-core"]["path"]).as_posix(),
                 "-DWIILLR_PRESENTATION_SOURCE_DIR=" + Path(providers["recomp-presentation-core"]["path"]).as_posix(),
                 "-DGXRUNTIME_DIR=" + (graphics_source / "GXRuntime").as_posix(),
                 "-DWIILLR_RELEASE_BIN_DIR=" + binary.as_posix()], environment=gpu_environment)

        if os.name == "nt":
            # Resolve one shared SDL3 package for the CPU and GPU.
            configure_graphics()
            sdk_cache = (graphics / "CMakeCache.txt").read_text()
            sdl = next((line.split("=", 1)[1] for line in sdk_cache.splitlines()
                        if line.startswith("SDL3_DIR:")), None)
            if not sdl or not Path(sdl).is_dir():
                raise ValueError("The Windows GPU configure did not provide a shared SDL3 SDK")
            common.append("-DSDL3_DIR=" + sdl)
    cpu = build / "cpu"
    initial = ["-DWIILLR_RELEASE_PRODUCT=" + args.product,
               "-DWIILLR_RELEASE_INPUTS=" + (inputs.as_posix() if inputs else ""),
               "-C", str(ROOT / "cmake/ReleaseBuild.cmake")]
    compressed = False
    product_definition = ["-DWIILLR_PRODUCT_CMAKE=" + product["cmake"]] if game else []
    if game:
        # Reset a prior development-only emitter override on incremental builds.
        functions = providers.get("powerpc-functions", providers["powerpc-recomp-core"])
        product_definition.append("-DWIILLR_FUNCTION_SOURCE_DIR=" + Path(functions["path"]).as_posix())
        from runtime_programs import write_program_table
        program_table = build / 'original-programs.inc'
        compressed = write_program_table(product, providers, inputs, program_table)
        product_definition.append('-DWIILLR_ORIGINAL_PROGRAMS=' + program_table.as_posix())
    if game:
        cover = launcher_cover(product, build)
        if cover:
            product["cover"] = str(cover)
        product_definition.append("-DWIILLR_COVER_ART=" + (cover.as_posix() if cover else ""))
    run(["cmake", "-S", str(ROOT), "-B", str(cpu), *initial, *common,
         *("-D" + definition for definition in cmake_definitions(providers)),
         *("-D" + definition for definition in args.cmake_definition), *product_definition],environment=gpu_environment)
    verify_cache(cpu / "CMakeCache.txt", providers)
    if args.configure_only:
        print('Product generation and configuration complete; no title compilation or package created.',flush=True)
        return 0
    targets = ["wiillr-native"] if game else list(TOOLS)
    run(["cmake", "--build", str(cpu), "--config", "Release", "--parallel", str(args.jobs), "--target", *targets],environment=gpu_environment)
    extension = ".exe" if os.name == "nt" else ""
    products = {"product": args.product, "version": args.version, "arch": arch,
                "engine": {"source_revision": subprocess.check_output(['git','-C',str(ROOT),'rev-parse','HEAD'],text=True).strip()},
                "assets": str(binary / "assets"), "dependency_dirs": [str(binary)],
                "licenses_dir": str(build / "licenses"), "input_identity": identity,
                "readme": product.get("readme", str(ROOT / "docs/developer-tools.md")),
                "consumer": product, "providers": providers, "build_profile": "hle",
                "source_archives": identity.get("source_archives", []),
                "source_readme": identity.get("source_readme"),
                "native_exe": None, "gx_library": None, "tool_executables": [], "runtime_libraries": []}
    if game:
        assert inputs is not None
        native = find_tool(cpu, "wiillr-native", extension)
        copy_product(native, binary / ("wiillr-native" + extension))
        if os.name != "nt":
            configure_graphics()
        run(["cmake", "--build", str(graphics), "--config", "Release", "--parallel", str(args.jobs),
             "--target", "gcnllr-native-gx"], environment=gpu_environment)
        library = "gcnllr-native-gx.dll" if os.name == "nt" else "libgcnllr-native-gx." + ("dylib" if sys.platform == "darwin" else "so")
        if not (binary / library).is_file():
            raise ValueError("Native graphics target did not produce " + library)
        if product['package'].get('Import')=='disc':
            # The unpackaged development executable uses the normal Play path.
            values={'Name':product['name'],**product['package'],'Graphics':library,'DspRom':'hle','DspCoef':'hle'}
            if any('\n' in str(v) or '\r' in str(v) for v in values.values()):
                raise ValueError('Invalid launcher configuration')
            (binary/'game.ini').write_text('[Game]\n'+''.join(f'{k}={v}\n' for k,v in values.items()),encoding='utf-8')
        products.update(native_exe=str(binary / ("wiillr-native" + extension)), gx_library=str(binary / library))
        graphics_cache = (graphics / "CMakeCache.txt").read_text()
        for line in graphics_cache.splitlines():
            if line.startswith("Dawn_DIR:"):
                dawn = Path(line.split("=", 1)[1])
                if len(dawn.parents) >= 3:
                    products["dependency_dirs"].append(str(dawn.parents[2] / "bin"))
        products["dependency_dirs"].append(str(graphics / "_deps/dawn_prebuilt-src/bin"))
    else:
        for name in TOOLS:
            source = find_tool(cpu, name, extension)
            destination = binary / (name + extension)
            copy_product(source, destination)
            products["tool_executables"].append(str(destination))
    if prefix:
        for root in prefix.split(";"):
            for name in ("bin", "lib"):
                candidate = Path(root) / name
                if candidate.is_dir():
                    products["dependency_dirs"].append(str(candidate.resolve()))
    # Include compiler-selected multiarch and runtime locations on Debian,
    # Arch and other native toolchains, after explicit dependency prefixes.
    products["dependency_dirs"].extend(compiler_runtime_directories(cpu))
    if os.name=='nt':
        import maintainer_tools
        from native_toolchain import runtime_directories
        products['dependency_dirs'].extend(str(path) for path in runtime_directories(gpu_environment))
    if game:
        products["dependency_dirs"].extend(compiler_runtime_directories(graphics))
    if os.name == "nt":
        redist = os.environ.get("WIILLR_REDIST_DIR")
        if redist and Path(redist).is_dir():
            products["dependency_dirs"].append(str(Path(redist).resolve()))
        for value in os.environ.get("PATH", "").split(os.pathsep):
            if value and Path(value).is_dir():
                products["dependency_dirs"].append(str(Path(value).resolve()))
    products["dependency_dirs"] = list(dict.fromkeys(products["dependency_dirs"]))
    if game and os.name == "nt":
        # Seed both packaging and unpackaged Play with one VC runtime set.
        # Resolving each DLL independently can mix incompatible PATH copies
        # with stale libraries in the incremental build directory.
        crt = ("msvcp140.dll", "msvcp140_atomic_wait.dll", "vcruntime140.dll", "vcruntime140_1.dll")
        candidates = [Path(os.environ[key]) for key in ("WIILLR_REDIST_DIR", "NATIVE_REDIST_DIR")
                      if os.environ.get(key)]
        candidates.extend(path for path in map(Path, products["dependency_dirs"])
                          if path.match("Microsoft.VC*.CRT"))
        runtime = next((folder for folder in candidates
                        if all((folder / dll).is_file() for dll in crt)), None)
        if runtime is None:
            raise ValueError("Set WIILLR_REDIST_DIR to the complete Visual C++ x64 CRT redistributable directory")
        products["runtime_libraries"].extend(str((runtime / dll).resolve()) for dll in crt)
        # Dawn loads these shader-compilation libraries dynamically; they are
        # absent from its PE import table and must be explicit packaging seeds.
        for name in ("dxcompiler.dll", "dxil.dll"):
            candidates = [Path(value) / name for value in products["dependency_dirs"]]
            companion = next((value for value in candidates if value.is_file()), None)
            if companion is None:
                raise ValueError("Dawn runtime companion was not found: " + name)
            products["runtime_libraries"].append(str(companion.resolve()))
    if compressed:
        decoder = Path((cpu / "compression-library.txt").read_text()).resolve(strict=True)
        products["runtime_libraries"].append(str(decoder))
        products["dependency_dirs"].append(str(decoder.parent))
    if game and os.name == "nt" and args.no_package and product['package'].get('Import') == 'disc':
        # The native GX loader deliberately excludes PATH. Keep unpackaged
        # Play usable with the same runtime closure as a packaged build.
        from artifact_closure import windows_closure
        seeds = [Path(products['native_exe']), Path(products['gx_library'])]
        for companion in map(Path, products['runtime_libraries']):
            target = binary / companion.name
            copy_product(companion, target)
            seeds.append(target)
        windows_closure(seeds, binary, list(map(Path, products['dependency_dirs'])), arch)
    licenses = build / "licenses"
    licenses.mkdir(exist_ok=True)
    if inputs and (inputs / "LICENSES").is_dir():
        shutil.copytree(inputs / "LICENSES", licenses, dirs_exist_ok=True)
    # Current project terms follow imported notices so inputs cannot replace them.
    shutil.copy2(ROOT / "LICENSE", licenses / "wiillr-GPL3.txt")
    shutil.copy2(ROOT / "LICENSING.md", licenses / "wiillr-LICENSING.md")
    shutil.copy2(ROOT / "LICENSES/PolyForm-Noncommercial-1.0.0.txt",
                 licenses / "PolyForm-Noncommercial-1.0.0.txt")
    if game:
        consumer = Path(product["product_file"]).parent
        readme=build/(product['archive_prefix']+'-README.md')
        readme.write_text(Path(product['readme']).read_text(encoding='utf-8')
            .replace('](docs/','](').replace('src="docs/','src="')
            .replace('](LICENSE)','](LICENSES/'+product['archive_prefix']+'-LICENSE)')
            .replace('](LICENSING.md)','](LICENSES/'+product['archive_prefix']+'-LICENSING.md)'),encoding='utf-8')
        products['readme']=str(readme)
        for name in ("LICENSE", "LICENSING.md"):
            shutil.copy2(consumer / name, licenses / (product["archive_prefix"] + "-" + name))
    # Record source roots; packaging uses the explicit notices and archives.
    products["source_roots"] = [str(ROOT)] + ([str(Path(product["product_file"]).parent)] if game else []) + ([str(inputs / "deps")] if inputs else [])
    products["inputs_dir"] = str(inputs) if inputs else None
    products['build_roots']=[str(build),str(cache)]
    cache_path=cpu/'CMakeCache.txt'
    settings={line.split(':',1)[0]:line.split('=',1)[1]
           for line in cache_path.read_text().splitlines()
           if ':' in line and '=' in line and not line.startswith(('#','//'))}
    def enabled(name):
        value=settings.get(name,'').upper()
        if value not in {'ON','OFF','TRUE','FALSE','YES','NO','1','0','Y','N'}:
            raise ValueError('Missing or unknown compiled build setting: '+name)
        return value in {'ON','TRUE','YES','1','Y'}
    products['release_configuration']={'build_type':settings['CMAKE_BUILD_TYPE'],
        'development':enabled('WIILLR_DEVELOPMENT'),
        'build_kind':'development' if enabled('WIILLR_DEVELOPMENT') else 'player',
        'diagnostic_rings':enabled('GCN_DIAGNOSTIC_RINGS'),
        'cost_ring':enabled('GCN_COST_RING'),'cpu_cache_sha256':digest(cache_path)}
    if game:
        products["native_sha256"] = digest(Path(products["native_exe"]))
        if settings.get("WIILLR_NATIVE_FUNCTIONS") == "ON":
            products["release_configuration"]["native_functions"] = {
                "provider_revision": functions["revision"], "dirty": functions["dirty"],
                "identity": (cpu / "dol-functions" / "identity").read_text().strip()}
        prepare_pipelines(product, products, core, graphics, binary, build / "build-products.json")
    (build / "build-products.json").write_text(json.dumps(products, indent=2) + "\n")
    if not args.no_package:
        command = [sys.executable, str(ROOT / "tools/package_release.py"), "--product", args.product,
                   "--version", args.version, "--build-dir", str(build), "--output-dir", str(args.output_dir.resolve()),
                   "--arch", arch]
        if game:
            command += ["--product-file", product["product_file"]]
            command += ['--repo',str(Path(product['product_file']).parent)]
            command += ["--native-exe", products["native_exe"], "--gx-library", products["gx_library"]]
        if inputs:
            command += ["--inputs-dir", str(inputs)]
        run(command)
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (ValueError, OSError, subprocess.CalledProcessError) as error:
        print("Build failed: " + str(error), file=sys.stderr)
        raise SystemExit(1)
