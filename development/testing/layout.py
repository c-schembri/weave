"""Keep feature ownership and repository navigation intact."""

from pathlib import Path
import re
import unittest
from urllib.parse import unquote


ROOT = Path(__file__).resolve().parents[2]


class SourceLayoutTests(unittest.TestCase):
    def test_shared_sources_have_component_owners(self):
        for name in ("scripts", "tests", "test_support", "cmake"):
            with self.subTest(directory=name):
                self.assertFalse((ROOT / name).exists(), f"Use a module or development component instead of {name}/")

    def test_relative_documentation_links_resolve(self):
        documents = [ROOT / "README.md", ROOT / "AGENTS.md"]
        for name in ("docs", "modules", "development"):
            documents.extend(path for path in (ROOT / name).rglob("*.md") if "vendor" not in path.parts)
        for document in documents:
            for target in re.findall(r"\]\(([^)]+)\)", document.read_text(encoding="utf-8")):
                if re.match(r"[a-zA-Z][a-zA-Z0-9+.-]*:", target) or target.startswith("#"):
                    continue
                path = unquote(target.partition("#")[0])
                with self.subTest(document=document.relative_to(ROOT), target=target):
                    self.assertTrue((document.parent / path).exists(), "Missing local documentation target")

    def test_public_headers_avoid_slow_standard_headers(self):
        slow = r"#include <(chrono|format|filesystem|iostream|sstream|fstream|iomanip|locale|regex|random|future|functional|charconv|algorithm)>"
        # The first three fall back to the full header when a standard library has no small one.
        # Only the drivers' own sources include migration_plan.hpp.
        allowed = {"core/detail/chrono.hpp", "core/detail/format.hpp", "core/detail/invoke.hpp",
                   "database/detail/migration_plan.hpp", "postgres/large_object_file.hpp"}
        headers = [ROOT / "modules" / "core" / "umbrella" / "weave"]
        for path in (ROOT / "modules").rglob("*.hpp"):
            parts = path.relative_to(ROOT / "modules").parts
            if "include" in parts and "vendor" not in parts:
                headers.append(path)
        self.assertGreater(len(headers), 50)
        for path in headers:
            if path.as_posix().partition("/include/weave/")[2] in allowed:
                continue
            with self.subTest(header=path.relative_to(ROOT)):
                self.assertNotRegex(path.read_text(encoding="utf-8"), slow)

    def test_redis_runtime_integration_is_development_owned(self):
        module = ROOT / "modules" / "redis"
        self.assertNotIn("weave::runtime", (module / "CMakeLists.txt").read_text(encoding="utf-8"))
        for source in module.rglob("*"):
            if source.suffix not in (".cpp", ".hpp"):
                continue
            with self.subTest(source=source.relative_to(ROOT)):
                self.assertNotRegex(source.read_text(encoding="utf-8"), r"#include\s*[<\"]weave/runtime\.hpp[>\"]")


if __name__ == "__main__":
    unittest.main()
