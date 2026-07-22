#!/usr/bin/env python3
"""Fail when API-surface profile exports drift from docs/component-map.md."""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
COMPONENT_MAP = ROOT / "docs" / "component-map.md"
PROFILE_DOC = ROOT / "docs" / "api-surface-profiles.md"
PROFILE_MANIFEST = ROOT / "docs" / "api-surface-manifest.json"
COMPONENT_REGISTRY = ROOT / "cmake" / "ConfluxComponentRegistry.cmake"
PROFILE_SOURCES = {
    "curated": ROOT / "src" / "facade" / "conflux_curated.cxx",
    "extended": ROOT / "src" / "facade" / "conflux_extended.cxx",
    "complete": ROOT / "src" / "facade" / "conflux_complete.cxx",
}
SURFACE_RANK = {
    "curated": 1,
    "selected": 1,
    "extended": 2,
    "complete": 3,
    "explicit-only": 4,
    "internal": 5,
}
PROFILE_MODULES = {
    "conflux.curated",
    "conflux.extended",
    "conflux.complete",
    "conflux.features",
}
DOC_ROW_RE = re.compile(
    r"^\|\s*`([^`]+)`\s*\|\s*`conflux::[^`]+`\s*\|\s*([^|]+?)\s*\|\s*([^|]+?)\s*\|",
    re.MULTILINE,
)
IMPORT_RE = re.compile(r"\bconflux(?:\.[A-Za-z0-9_]+)+\b")
EXPORT_IMPORT_RE = re.compile(r"^\s*export\s+import\s+(conflux(?:\.[A-Za-z0-9_]+)+)\s*;", re.MULTILINE)
MODULE_DECL_RE = re.compile(r"^\s*export\s+module\s+(conflux(?:[.:][A-Za-z0-9_]+)+)\s*;", re.MULTILINE)
MODULE_EXPORT_IMPORT_RE = re.compile(
    r"^\s*export\s+import\s+(conflux(?:[.:][A-Za-z0-9_]+)+|:[A-Za-z0-9_]+)\s*;",
    re.MULTILINE,
)


def documented_surfaces() -> dict[str, str]:
    text = COMPONENT_MAP.read_text(encoding="utf-8")
    surfaces: dict[str, str] = {}
    for component, imports_cell, surface_cell in DOC_ROW_RE.findall(text):
        surface = surface_cell.strip().strip("`")
        if surface not in SURFACE_RANK:
            continue
        modules = set(IMPORT_RE.findall(imports_cell))
        if not modules:
            continue
        for module in modules:
            existing = surfaces.get(module)
            if existing and SURFACE_RANK[existing] <= SURFACE_RANK[surface]:
                continue
            surfaces[module] = surface
    return surfaces


def profile_exports() -> dict[str, set[str]]:
    exports: dict[str, set[str]] = {}
    for profile, path in PROFILE_SOURCES.items():
        text = path.read_text(encoding="utf-8")
        exports[profile] = set(EXPORT_IMPORT_RE.findall(text))
    return exports


def manifest_exports() -> dict[str, set[str]]:
    data = json.loads(PROFILE_MANIFEST.read_text(encoding="utf-8"))
    profiles = data.get("profiles")
    if not isinstance(profiles, dict):
        raise ValueError("api-surface manifest must contain object key `profiles`")
    out: dict[str, set[str]] = {}
    for profile in PROFILE_SOURCES:
        modules = profiles.get(profile)
        if not isinstance(modules, list) or not all(isinstance(item, str) for item in modules):
            raise ValueError(f"api-surface manifest profile `{profile}` must be a list of module names")
        out[profile] = set(modules)
    return out


def manifest_transitive() -> dict[str, set[str]]:
    data = json.loads(PROFILE_MANIFEST.read_text(encoding="utf-8"))
    transitive = data.get("transitive")
    if not isinstance(transitive, dict):
        raise ValueError("api-surface manifest must contain object key `transitive`")
    out: dict[str, set[str]] = {}
    for profile in PROFILE_SOURCES:
        modules = transitive.get(profile)
        if not isinstance(modules, list) or not all(isinstance(item, str) for item in modules):
            raise ValueError(f"api-surface manifest transitive `{profile}` must be a list of module names")
        out[profile] = set(modules)
    return out


def manifest_requestable() -> set[str]:
    data = json.loads(PROFILE_MANIFEST.read_text(encoding="utf-8"))
    requestable = data.get("requestable_components")
    if not isinstance(requestable, list) or not all(isinstance(item, str) for item in requestable):
        raise ValueError("api-surface manifest must contain string list `requestable_components`")
    return set(requestable)


def registry_requestable() -> set[str]:
    entries = re.findall(
        r'"[^|]+\|([^|]+)\|REQUESTABLE\|[^\"]+"',
        COMPONENT_REGISTRY.read_text(encoding="utf-8"),
    )
    return set(entries)


def module_export_graph() -> dict[str, set[str]]:
    graph: dict[str, set[str]] = {}
    for path in sorted(ROOT.joinpath("src").rglob("*.cxx")) + sorted(ROOT.joinpath("src").rglob("*.cppm")):
        text = path.read_text(encoding="utf-8")
        declaration = MODULE_DECL_RE.search(text)
        if declaration is None:
            continue
        module = declaration.group(1)
        exports: set[str] = set()
        for imported in MODULE_EXPORT_IMPORT_RE.findall(text):
            if imported.startswith(":"):
                exports.add(module.split(":", 1)[0] + imported)
            else:
                exports.add(imported)
        graph[module] = exports
    return graph


def export_closure(roots: set[str], graph: dict[str, set[str]]) -> set[str]:
    pending = list(roots)
    seen: set[str] = set()
    while pending:
        module = pending.pop()
        if module in seen:
            continue
        seen.add(module)
        pending.extend(graph.get(module, set()) - seen)
    return seen


def documented_profile_modules() -> set[str]:
    return set(IMPORT_RE.findall(PROFILE_DOC.read_text(encoding="utf-8")))


def main() -> int:
    failures: list[str] = []
    surfaces = documented_surfaces()
    exports = profile_exports()
    manifest = manifest_exports()
    transitive = manifest_transitive()
    allowed_requestable = manifest_requestable()
    graph = module_export_graph()
    documented_profiles = documented_profile_modules()

    actual_requestable = registry_requestable()
    for component in sorted(allowed_requestable - actual_requestable):
        failures.append(f"component registry no longer exposes allowed requestable component `{component}`")
    for component in sorted(actual_requestable - allowed_requestable):
        failures.append(f"component registry exposes unclassified requestable component `{component}`")

    for profile, modules in exports.items():
        expected = manifest[profile]
        if modules != expected:
            for module in sorted(expected - modules):
                failures.append(
                    f"{PROFILE_SOURCES[profile].relative_to(ROOT)} is missing manifest export `{module}`"
                )
            for module in sorted(modules - expected):
                failures.append(
                    f"{PROFILE_SOURCES[profile].relative_to(ROOT)} exports `{module}` not listed in "
                    f"{PROFILE_MANIFEST.relative_to(ROOT)}"
                )

        profile_rank = SURFACE_RANK[profile]
        for module in sorted(modules - PROFILE_MODULES):
            surface = surfaces.get(module)
            if surface is None:
                failures.append(
                    f"{PROFILE_SOURCES[profile].relative_to(ROOT)} exports undocumented module `{module}`"
                )
                continue
            surface_rank = SURFACE_RANK[surface]
            if surface_rank > profile_rank:
                failures.append(
                    f"{PROFILE_SOURCES[profile].relative_to(ROOT)} exports `{module}` "
                    f"from `{profile}`, but component-map classifies it as `{surface}`"
                )

        actual_transitive = export_closure(modules, graph)
        allowed_transitive = transitive[profile]
        for module in sorted(allowed_transitive - actual_transitive):
            failures.append(
                f"{PROFILE_SOURCES[profile].relative_to(ROOT)} no longer transitively exports allowed module `{module}`"
            )
        for module in sorted(actual_transitive - allowed_transitive):
            failures.append(
                f"{PROFILE_SOURCES[profile].relative_to(ROOT)} transitively exports unclassified module `{module}`"
            )

    for profile, modules in manifest.items():
        for module in sorted(modules - PROFILE_MODULES):
            if module not in documented_profiles:
                failures.append(
                    f"{PROFILE_MANIFEST.relative_to(ROOT)} lists `{module}` for `{profile}`, but "
                    f"{PROFILE_DOC.relative_to(ROOT)} does not mention it"
                )

    if failures:
        print("api-surface map guard failed:", file=sys.stderr)
        for failure in failures:
            print(failure, file=sys.stderr)
        return 1

    print("api-surface map: ok")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except ValueError as exc:
        print(f"api-surface map guard failed: {exc}", file=sys.stderr)
        raise SystemExit(1)
