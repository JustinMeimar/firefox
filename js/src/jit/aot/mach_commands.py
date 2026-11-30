# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.

import functools
import hashlib
import logging
import os
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

from AOTImageFormat import AOTImageFormat
from mach.decorators import Command, CommandArgument, SubCommand
from mach.registrar import Registrar
from mozbuild.base import BuildEnvironmentNotFoundException
from PackAOTImage import PACKED_DIR, AmberMonkeyError, iter_corpus, pack, read_image

COMMAND = "ambermonkey"


def _resolve_path(path, cwd=None):
    path = Path(path).expanduser()
    if not path.is_absolute():
        path = Path(cwd or Path.cwd()) / path
    return path.resolve()


def _executable_path(objdir, name):
    path = Path(objdir) / "dist" / "bin" / name
    if sys.platform == "win32":
        path = path.with_suffix(".exe")
    return path


def _paths(command_context):
    objdir = Path(command_context.topobjdir)
    image_dir = objdir / "js" / "src" / "jit" / "aot"
    return {
        "objdir": objdir,
        "format": image_dir / "AOTImageFormat.inc",
        "identities": image_dir / "build-identities",
        "image": image_dir / PACKED_DIR / "AOTImage.inc",
        "shell": _executable_path(objdir, "js"),
        "firefox": _executable_path(objdir, "firefox"),
    }


def _expected_executables(command_context, paths):
    if command_context.substs.get("MOZ_BUILD_APP") == "browser":
        return [paths["firefox"]]
    return [paths["shell"]]


def _validate_configuration(command_context, paths):
    try:
        enabled = command_context.substs.get("ENABLE_JS_AOT")
    except BuildEnvironmentNotFoundException as exc:
        raise AmberMonkeyError(
            f"No configured build found at {paths['objdir']}. "
            "Set MOZCONFIG to the config used for your AOT build, "
            "or configure and build with --enable-aot."
        ) from exc
    if not enabled:
        raise AmberMonkeyError(
            f"The selected build at {paths['objdir']} is not AOT-enabled. "
            "Set MOZCONFIG to the config used for your AOT build, "
            "or add --enable-aot to this build's config and rebuild."
        )


def _validate_build(command_context, paths):
    _validate_configuration(command_context, paths)
    missing = [
        path
        for path in _expected_executables(command_context, paths)
        if not path.is_file()
    ]
    if missing:
        formatted = "\n  ".join(str(path) for path in missing)
        raise AmberMonkeyError(
            f"Stage-1 executable(s) missing:\n  {formatted}\n"
            "Build the empty-image stage 1 before packing a corpus."
        )


def _load_corpus(corpus, format):
    corpus = _resolve_path(corpus)
    return corpus, list(iter_corpus(corpus, format))


def _corpus_hash(corpus, paths):
    digest = hashlib.sha256()
    for path in sorted(paths, key=lambda path: path.name):
        data = path.read_bytes()
        name = path.relative_to(corpus).as_posix().encode()
        digest.update(len(name).to_bytes(8, "little"))
        digest.update(name)
        digest.update(len(data).to_bytes(8, "little"))
        digest.update(data)
    return digest.hexdigest()


def _read_image(path, format):
    data = path.read_bytes()
    header, entries = read_image(data, format)
    return {
        "path": path,
        "kind_names": format.kind_names,
        "hash": hashlib.sha256(data).hexdigest(),
        "version": header["version"],
        "build_identity": header["buildIdentity"].hex(),
        "image_size": len(data),
        "text_offset": header["textOffset"],
        "text_size": header["textSize"],
        "entries": entries,
    }


def _format_image_preview(image, limit):
    totals = Counter()
    for entry in image["entries"]:
        totals[(entry["kind"], "count")] += 1
        for field in ("keySize", "metadataSize", "textSize"):
            totals[(entry["kind"], field)] += entry[field]

    lines = [
        f"Image:       {image['path']}",
        f"Image hash:  {image['hash']}",
        f"Format:      AOTI {image['version']:#010x}",
        f"Build identity: {image['build_identity']}",
        f"Entries:     {len(image['entries'])}",
        f"Image size:  {image['image_size']:,} bytes",
        f"Text:        {image['text_size']:,} bytes at offset {image['text_offset']:,}",
        "",
        "Kind                         Count     Key (bytes) Metadata (bytes)  Text (bytes)",
    ]
    for kind in sorted({entry["kind"] for entry in image["entries"]}):
        name = image["kind_names"][kind]
        lines.append(
            f"{name:<28} {totals[(kind, 'count')]:>5} "
            f"{totals[(kind, 'keySize')]:>14,} {totals[(kind, 'metadataSize')]:>14,} "
            f"{totals[(kind, 'textSize')]:>15,}"
        )
    if limit:
        lines.extend([
            "",
            f"First {min(limit, len(image['entries']))} entries:",
            "#    Kind                   Probe       Identity         Key (B)    Meta (B)  Text offset / size (bytes)",
        ])
        for index, entry in enumerate(image["entries"][:limit]):
            name = image["kind_names"][entry["kind"]]
            lines.append(
                f"{index:<4} {name:<22} {entry['probeHash']:#010x} "
                f"{entry['identityHash'].hex()[:12]} {entry['keySize']:>10,} "
                f"{entry['metadataSize']:>10,} {entry['textOffset']:>11,} / "
                f"{entry['textSize']:,}"
            )
    return "\n".join(lines)


def _clean_environment():
    return {
        key: value
        for key, value in os.environ.items()
        if not key.startswith("JIT_OPTION_") and key != "IONFLAGS"
    }


def _record_argv(shell, corpus, workload=None):
    argv = [
        str(shell),
        f"--aot-record={corpus}",
        "--aot-record-self-hosted",
        "--no-ion",
    ]
    if workload:
        argv.extend(["-f", str(workload)])
    else:
        argv.extend(["-e", "quit(0);"])
    return argv


def _reporting_errors(command):
    @functools.wraps(command)
    def wrapper(command_context, *args, **kwargs):
        try:
            return command(command_context, *args, **kwargs)
        except AmberMonkeyError as exc:
            command_context.log(logging.ERROR, COMMAND, {"error": str(exc)}, "{error}")
            return 1

    return wrapper


def _pack(command_context, corpus):
    paths = _paths(command_context)
    _validate_build(command_context, paths)
    format = AOTImageFormat.load(paths["format"])
    corpus, artifacts = _load_corpus(corpus, format)
    pack(
        artifacts,
        sorted(paths["identities"].glob("*.bin")),
        paths["image"],
        format,
    )
    return {
        "paths": paths,
        "corpus": corpus,
        "corpus_hash": _corpus_hash(corpus, [Path(artifact.source) for artifact in artifacts]),
        "image_hash": hashlib.sha256(paths["image"].read_bytes()).hexdigest(),
    }


def _relink(command_context):
    return command_context._mach_context.commands.dispatch(
        "build", command_context._mach_context, what=["binaries"]
    )


def _run_test_stage(command_context, label, argv, env=None):
    with tempfile.TemporaryFile(mode="w+t", encoding="utf-8") as output:
        print(f" -- {label:<18}", end="", flush=True)
        try:
            result = subprocess.run(
                argv,
                cwd=command_context.topsrcdir,
                env=env,
                stdout=output,
                stderr=subprocess.STDOUT,
                check=False,
            )
        except OSError:
            print(" FAILED")
            raise
        if result.returncode:
            print(" FAILED")
            output.seek(0)
            raise AmberMonkeyError(
                f"{label} exited with status {result.returncode}.\n{output.read()}"
            )
    print(" SUCCESS")


def _print_summary(command_context, result):
    paths = result["paths"]
    lines = [
        f"Corpus:      {result['corpus']}",
        f"Corpus hash: {result['corpus_hash']}",
        f"Image hash:  {result['image_hash']}",
        f"Image:       {paths['image']}",
        f"Objdir:      {paths['objdir']}",
    ]
    command_context.log(logging.INFO, COMMAND, {}, "\n".join(lines))


@Command(
    "ambermonkey",
    category="build",
    description="Record, pack, relink, clean, and test AmberMonkey AOT images.",
)
def ambermonkey(command_context):
    print("Usage: ./mach ambermonkey <command> [options]\n")
    subcommands = Registrar.command_handlers[COMMAND].subcommand_handlers
    for name, handler in sorted(subcommands.items()):
        print(f"  {name:12} {handler.description}")
    print("\nSet MOZCONFIG to the config used for your AOT build.")
    print("\nRun ./mach ambermonkey <command> --help for options.")
    return 0


@SubCommand(
    "ambermonkey",
    "clean",
    description="Remove the packed AOT image; the next build embeds an empty image.",
)
@_reporting_errors
def ambermonkey_clean(command_context):
    paths = _paths(command_context)
    _validate_configuration(command_context, paths)
    paths["image"].unlink(missing_ok=True)
    command_context.log(
        logging.INFO,
        COMMAND,
        {},
        f"Removed packed AOT image from {paths['image'].parent}.\n"
        "Rebuild before recording a fresh corpus. Recorded corpora are preserved.",
    )
    return 0


@SubCommand(
    "ambermonkey",
    "record",
    description="Record an AOT corpus with the stage-1 shell.",
)
@CommandArgument(
    "--corpus", required=True, help="Directory to receive recorded .aotb files."
)
@CommandArgument(
    "--workload", "-w", default=None, help="Optional JS workload to record."
)
@_reporting_errors
def ambermonkey_record(command_context, corpus, workload=None):
    paths = _paths(command_context)
    _validate_build(command_context, paths)
    if not paths["shell"].is_file():
        raise AmberMonkeyError(
            f"Recording requires a stage-1 JS shell at {paths['shell']}; "
            "select an AOT-enabled JS-shell objdir."
        )
    corpus = _resolve_path(corpus)
    corpus.mkdir(parents=True, exist_ok=True)
    workload = _resolve_path(workload) if workload else None
    if workload and not workload.is_file():
        raise AmberMonkeyError(f"Workload does not exist: {workload}")
    rc = command_context.run_process(
        _record_argv(paths["shell"], corpus, workload),
        explicit_env=_clean_environment(),
        pass_thru=True,
        ensure_exit_code=False,
    )
    if rc:
        return rc
    corpus, artifacts = _load_corpus(corpus, AOTImageFormat.load(paths["format"]))
    command_context.log(
        logging.INFO,
        COMMAND,
        {},
        f"Corpus:      {corpus}\n"
        f"Corpus hash: {_corpus_hash(corpus, [Path(artifact.source) for artifact in artifacts])}",
    )
    return 0


@SubCommand(
    "ambermonkey",
    "pack",
    description="Validate and deterministically pack an existing corpus.",
)
@CommandArgument(
    "--corpus", required=True, help="Directory containing recorded .aotb files."
)
@_reporting_errors
def ambermonkey_pack(command_context, corpus):
    result = _pack(command_context, corpus)
    _print_summary(command_context, result)
    return 0


@SubCommand(
    "ambermonkey",
    "show-image",
    description="Preview the contents of a packed AOT image.",
)
@CommandArgument(
    "--image",
    default=None,
    help="Image to inspect (default: the selected objdir's packed image).",
)
@CommandArgument(
    "--limit",
    type=int,
    default=12,
    help="Maximum manifest entries to show; use 0 for totals only.",
)
@_reporting_errors
def ambermonkey_show_image(command_context, image=None, limit=12):
    if limit < 0:
        raise AmberMonkeyError("--limit must be zero or greater.")
    paths = _paths(command_context)
    path = _resolve_path(image) if image else paths["image"]
    format = AOTImageFormat.load(paths["format"])
    preview = _format_image_preview(_read_image(path, format), limit)
    command_context.log(logging.INFO, COMMAND, {}, preview)
    return 0


@SubCommand(
    "ambermonkey",
    "relink",
    description="Relink binaries with the currently packed objdir image.",
)
@_reporting_errors
def ambermonkey_relink(command_context):
    paths = _paths(command_context)
    _validate_build(command_context, paths)
    if not paths["image"].is_file():
        raise AmberMonkeyError(
            "No packed objdir image found; run `./mach ambermonkey pack --corpus PATH` first."
        )
    return _relink(command_context)

@SubCommand(
    "ambermonkey", "test", description="Record jit-tests and test the linked AOT image."
)
@CommandArgument("-j", "--jobs", type=int, help="Number of concurrent jit-tests.")
@CommandArgument("--timeout", type=int, help="Timeout per jit-test in seconds.")
@_reporting_errors
def ambermonkey_test(command_context, jobs=None, timeout=None):
    jit_test_args = []
    if jobs:
        jit_test_args += ["-j", str(jobs)]
    if timeout:
        jit_test_args += ["-t", str(timeout)]
    paths = _paths(command_context)
    _validate_build(command_context, paths)
    if not paths["shell"].is_file():
        raise AmberMonkeyError(
            f"Testing requires a JS shell at {paths['shell']}; "
            "select an AOT-enabled JS-shell objdir."
        )
    mach = [
        sys.executable,
        str(Path(command_context.topsrcdir) / "mach"),
        "ambermonkey",
    ]
    jit_test = (
        Path(command_context.topsrcdir) / "js" / "src" / "jit-test" / "jit_test.py"
    )
    with tempfile.TemporaryDirectory(prefix="ambermonkey-corpus-") as corpus:
        _run_test_stage(
            command_context,
            "recording builtins",
            mach + ["record", "--corpus", corpus],
        )
        _run_test_stage(
            command_context,
            "recording jit-tests",
            [
                sys.executable,
                str(jit_test),
                *jit_test_args,
                f"--args=--aot-record={corpus} --no-ion",
                str(paths["shell"]),
            ],
            env=_clean_environment(),
        )
        _run_test_stage(
            command_context, "packing image", mach + ["pack", "--corpus", corpus]
        )
        _run_test_stage(command_context, "relinking", mach + ["relink"])
        _run_test_stage(
            command_context,
            "testing jit-tests",
            [
                sys.executable,
                str(jit_test),
                *jit_test_args,
                "--args=--aot",
                str(paths["shell"]),
            ],
            env=_clean_environment(),
        )
    return 0