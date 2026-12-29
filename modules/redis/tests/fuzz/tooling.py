"""Check corpus preparation and argument safety without running a fuzzing campaign."""

from pathlib import Path
import tempfile
import unittest
import run


class FuzzToolingTests(unittest.TestCase):
    def test_corpus_preserves_binary_resp_and_existing_findings(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory)
            corpus = run.prepare_corpus(output)
            seeds = [path.read_bytes() for path in corpus.iterdir()]
            self.assertGreater(len(seeds), 20)
            self.assertIn(b"+OK\r\n", seeds)
            self.assertTrue(any(b"\x00" in data for data in seeds))
            finding = corpus / "existing-finding"
            finding.write_bytes(b"retained")
            run.prepare_corpus(output)
            self.assertEqual(finding.read_bytes(), b"retained")

    def test_command_is_a_bounded_argument_list_with_space_safe_paths(self):
        output = Path("build output")
        arguments = run.command(Path("compiler output/fuzzer"), output, output / "corpus", 30)
        self.assertEqual(arguments[0], str(Path("compiler output/fuzzer")))
        self.assertIn("-max_total_time=30", arguments)
        self.assertIn("-timeout=5", arguments)
        self.assertIn("-rss_limit_mb=1024", arguments)
        self.assertIn("-artifact_prefix=build output/", arguments)
        self.assertFalse(any(value.startswith("-jobs=") for value in arguments))


if __name__ == "__main__":
    unittest.main()
