import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tools"))
import pe_version  # noqa: E402


class TestPeVersionCommitSuffix(unittest.TestCase):
    def test_normalize_short_commit(self):
        self.assertEqual(pe_version.normalize_short_commit("ACE9722"), "ace9722")
        self.assertEqual(
            pe_version.normalize_short_commit("ace97221234567890abcdef1234567890abcdef1"),
            "ace9722",
        )
        self.assertEqual(pe_version.normalize_short_commit("unknown"), "")
        self.assertEqual(pe_version.normalize_short_commit("123456"), "")
        self.assertEqual(pe_version.normalize_short_commit("zzzzzzz"), "")

    def test_append_commit_suffix_idempotent(self):
        self.assertEqual(
            pe_version.append_commit_suffix("2026.12.21", "ACE9722abcdef"),
            "2026.12.21-ace9722",
        )
        self.assertEqual(
            pe_version.append_commit_suffix("2026.12.21-ace9722", "1112223"),
            "2026.12.21-ace9722",
        )
        self.assertEqual(
            pe_version.append_commit_suffix("2026.12.21", "unknown"),
            "2026.12.21",
        )

    def test_derive_version_code_with_commit_suffix(self):
        self.assertEqual(pe_version.derive_version_code("2026.12.21-ace9722", 1), 20261221)

    def test_resolve_app_metadata_appends_commit_suffix(self):
        manifest = os.path.join(os.path.dirname(__file__), "..", "apps", "sai2", "manifest.json")
        meta = pe_version.resolve_app_metadata(manifest, None, commit_sha="Ace9722deadbeef")
        self.assertTrue(meta["versionName"].endswith("-ace9722"))
        self.assertEqual(meta["commitSha"], "ace9722")
        self.assertGreater(meta["versionCode"], 0)


if __name__ == "__main__":
    unittest.main()
