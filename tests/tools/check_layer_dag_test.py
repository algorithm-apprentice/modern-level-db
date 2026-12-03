import sys
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import check_layer_dag


class LayerDagCheckTest(unittest.TestCase):
    def make_repo(self, files):
        temporary = tempfile.TemporaryDirectory(prefix="modern-layer-dag-")
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name) / "repo"
        for rel, content in files.items():
            path = root / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(content, encoding="utf-8", newline="\n")
        return root

    def test_repository_passes(self):
        self.assertEqual(check_layer_dag.check_repository(ROOT), [])

    def test_rejects_upward_include(self):
        root = self.make_repo(
            {
                "src/memory/bad.h": '#include "engine/database.h"\n',
                "src/engine/database.h": "class DatabaseEngine {};\n",
            }
        )
        findings = check_layer_dag.check_repository(root)
        self.assertEqual(len(findings), 1)
        self.assertIn("forbidden layer include from 'memory' to 'engine'", findings[0].message)

    def test_rejects_upward_friend_class(self):
        root = self.make_repo(
            {
                "src/memory/memtable.h": (
                    "class WriteBufferState;\n"
                    "class MemTable {\n"
                    "    friend class WriteBufferState;\n"
                    "};\n"
                ),
                "src/engine/write_buffer_state.h": "class WriteBufferState final {\n};\n",
            }
        )
        findings = check_layer_dag.check_repository(root)
        self.assertEqual(len(findings), 1)
        self.assertIn("forbidden upward friend from 'memory' to 'WriteBufferState'", findings[0].message)

    def test_allows_lower_layer_include_and_same_layer_friend(self):
        root = self.make_repo(
            {
                "include/modern_leveldb/base/bytes.h": "struct ByteView {};\n",
                "src/format/internal_key.h": '#include "modern_leveldb/base/bytes.h"\n',
                "src/memory/memtable.h": (
                    '#include "format/internal_key.h"\n'
                    "class MemTable {\n"
                    "    friend class MemTableHelper;\n"
                    "};\n"
                ),
                "src/memory/helper.h": "class MemTableHelper {\n};\n",
            }
        )
        self.assertEqual(check_layer_dag.check_repository(root), [])

    def test_rejects_diagnostics_including_engine(self):
        root = self.make_repo(
            {
                "src/diagnostics/dump.cc": '#include "engine/database.h"\n',
                "src/engine/database.h": "class DatabaseEngine {\n};\n",
            }
        )
        findings = check_layer_dag.check_repository(root)
        self.assertEqual(len(findings), 1)
        self.assertIn("forbidden layer include from 'diagnostics' to 'engine'", findings[0].message)


if __name__ == "__main__":
    unittest.main()
