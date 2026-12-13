#!/usr/bin/env python3
from __future__ import annotations

import tempfile
from pathlib import Path

import module_header_bridge as bridge


def check_conditional_partition_import_std_rewrite() -> None:
    with tempfile.TemporaryDirectory() as temp_dir:
        root = Path(temp_dir)
        source = root / "conditional_partition.cxx"
        source.write_text(
            """module;
#include <sys/socket.h>

#if CONFLUX_BUILD_FUZZ
export module conflux.example:detail;
#else
module conflux.example:detail;
#endif

import std;
import conflux.work.root;

namespace conflux::example {
std::string value();
auto indices() { return std::views::iota(0, 3); }
void yield() { std::this_thread::yield(); }
std::binary_semaphore ready{0};
conflux::work::root::Task<void> ready_task() { co_return; }
}
""",
            encoding="utf-8",
        )
        unit = bridge.discover_module_unit(source, root)
        assert unit is not None
        assert unit.uses_std
        assert unit.is_interface
        assert unit.is_partition

        overlay = bridge.transform_to_module_no_import_source(unit)
        assert "import std;" not in overlay
        assert "export module conflux.example:detail;" in overlay
        assert "module conflux.example:detail;" in overlay
        assert overlay.index("#include <string>") < overlay.index("#if CONFLUX_BUILD_FUZZ")
        assert overlay.index("#include <ranges>") < overlay.index("#if CONFLUX_BUILD_FUZZ")
        assert overlay.index("#include <thread>") < overlay.index("#if CONFLUX_BUILD_FUZZ")
        assert overlay.index("#include <semaphore>") < overlay.index("#if CONFLUX_BUILD_FUZZ")
        assert overlay.index("#include <coroutine>") < overlay.index("#if CONFLUX_BUILD_FUZZ")


def main() -> int:
    check_conditional_partition_import_std_rewrite()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
