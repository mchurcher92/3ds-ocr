import io
import json
import lzma
import os
import re
import shutil
import sqlite3
import subprocess
import sys
import tarfile
import tempfile
import time
import unittest
import urllib.error
import urllib.request
from unittest import mock

import anki_dialog
import dict_updater
import git_updater
import japanese_word_meta
import ocr_launcher
import ocr_server
import psk_store


class TestDictUpdaterSecurity(unittest.TestCase):
    def test_https_only_redirect_handler_blocks_downgrade(self) -> None:
        handler = dict_updater._HTTPSOnlyRedirectHandler()
        req = urllib.request.Request("https://example.com/file.tar.gz")
        with self.assertRaises(ValueError):
            handler.redirect_request(
                req,
                io.BytesIO(b""),
                302,
                "Found",
                {},
                "http://evil.example.com/file.tar.gz",
            )

    def test_pinned_dict_sources_have_https_and_sha256(self) -> None:
        for asset_id in ("kanji_stroke_font", "kangxi_radicals"):
            self.assertIn(asset_id, dict_updater.PINNED_DICT_SOURCES)
            url, sha256, ver = dict_updater.PINNED_DICT_SOURCES[asset_id]
            self.assertTrue(url.startswith("https://"), f"{asset_id} URL must be HTTPS")
            self.assertRegex(sha256, r"^[0-9a-f]{64}$", f"{asset_id} SHA-256 must be 64 hex chars")
            self.assertTrue(ver)

    def test_extract_single_tar_member_enforces_max_bytes_plain(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tar_path = os.path.join(td, "plain.tar")
            dest_path = os.path.join(td, "out.bin")
            payload = b"A" * 4096
            with tarfile.open(tar_path, "w") as tf:
                info = tarfile.TarInfo("payload.bin")
                info.size = len(payload)
                tf.addfile(info, io.BytesIO(payload))

            with self.assertRaises(RuntimeError):
                dict_updater._extract_single_tar_member(
                    tar_path,
                    predicate=lambda n: n == "payload.bin",
                    dest_path=dest_path,
                    max_bytes=1024,
                )
            self.assertFalse(os.path.exists(dest_path))

    def test_extract_single_tar_member_enforces_max_bytes_xz_bomb(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tar_path = os.path.join(td, "bomb.tar")
            dest_path = os.path.join(td, "out.bin")
            compressed = lzma.compress(b"\x00" * (2 * 1024 * 1024))
            with tarfile.open(tar_path, "w") as tf:
                info = tarfile.TarInfo("jamdict.db.xz")
                info.size = len(compressed)
                tf.addfile(info, io.BytesIO(compressed))

            with self.assertRaises(RuntimeError):
                dict_updater._extract_single_tar_member(
                    tar_path,
                    predicate=lambda n: n == "jamdict.db.xz",
                    dest_path=dest_path,
                    max_bytes=64 * 1024,
                )
            self.assertFalse(os.path.exists(dest_path))


class TestOcrServerSecurity(unittest.TestCase):
    def test_no_pickle_imported_in_ocr_server(self) -> None:
        self.assertFalse(hasattr(ocr_server, "pickle"))

    def test_yomitan_terms_cache_uses_json_and_ignores_pkl(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            dict_dir = os.path.join(td, "dictionaries")
            cache_dir = os.path.join(dict_dir, ".cache")
            os.makedirs(cache_dir, exist_ok=True)
            db_path = os.path.join(cache_dir, "sample.db")
            terms_json = os.path.join(cache_dir, "sample.terms.json")
            legacy_pkl = os.path.join(cache_dir, "sample.terms.pkl")

            conn = sqlite3.connect(db_path)
            conn.execute("CREATE TABLE entries (id INTEGER PRIMARY KEY, term TEXT, reading TEXT, headword TEXT, pos TEXT, glosses TEXT, score INTEGER, dict_title TEXT)")
            conn.execute("CREATE TABLE search_index (lookup_key TEXT, entry_id INTEGER)")
            conn.execute("INSERT INTO entries VALUES (1, '猫', 'ねこ', '猫', 'n', '[\"cat\"]', 0, 'Sample')")
            conn.execute("INSERT INTO search_index VALUES ('猫', 1)")
            conn.execute("INSERT INTO search_index VALUES ('ねこ', 1)")
            conn.commit()
            conn.close()

            # Write invalid pickle bytes that would fail/execute if ever loaded, plus malformed JSON
            with open(legacy_pkl, "wb") as f:
                f.write(b"cos\nsystem\n(S'echo pwned'\ntR.")
            with open(terms_json, "w", encoding="utf-8") as f:
                f.write("{bad json")

            mgr = ocr_server.YomitanDictionaryManager.__new__(ocr_server.YomitanDictionaryManager)
            mgr.cache_dir = cache_dir
            mgr._db_conns = []
            mgr.known_terms = set()
            mgr.loaded_dicts = []
            try:
                ok = mgr._open_cached_db(db_path, terms_json, "Sample", 1)
                self.assertTrue(ok)
                self.assertEqual(mgr.known_terms, {"猫", "ねこ"})
                with open(terms_json, "r", encoding="utf-8") as f:
                    rebuilt = json.load(f)
                self.assertEqual(set(rebuilt), {"猫", "ねこ"})
            finally:
                for c in mgr._db_conns:
                    c.close()

    def test_private_ip_rate_limiting_and_loopback_exemption(self) -> None:
        with ocr_server._auth_lock:
            ocr_server._auth_failures.clear()

        try:
            # Loopback is exempt
            for _ in range(15):
                ocr_server._record_auth_result("127.0.0.1", False)
            self.assertFalse(ocr_server._is_ip_banned("127.0.0.1"))

            # Private IP allowed up to 9 failures, banned on 10th
            priv_ip = "192.168.1.50"
            for _ in range(9):
                ocr_server._record_auth_result(priv_ip, False)
            self.assertFalse(ocr_server._is_ip_banned(priv_ip))
            ocr_server._record_auth_result(priv_ip, False)
            self.assertTrue(ocr_server._is_ip_banned(priv_ip))

            # Public IP banned on 3rd failure
            pub_ip = "8.8.8.8"
            for _ in range(2):
                ocr_server._record_auth_result(pub_ip, False)
            self.assertFalse(ocr_server._is_ip_banned(pub_ip))
            ocr_server._record_auth_result(pub_ip, False)
            self.assertTrue(ocr_server._is_ip_banned(pub_ip))
        finally:
            with ocr_server._auth_lock:
                ocr_server._auth_failures.clear()

    def test_upload_only_media_proxy_rejects_unauthenticated_post(self) -> None:
        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        with ocr_server._upload_only_media_proxy("https://sync.ankiweb.net/") as proxy_url:
            base_url = re.sub(r"^((?:http://[^/]+)).*$", r"\1", proxy_url)
            req = urllib.request.Request(base_url + "/msync/mediaChanges", data=b"{}", method="POST")
            with self.assertRaises(urllib.error.HTTPError) as ctx:
                opener.open(req, timeout=5)
            self.assertEqual(ctx.exception.code, 403)
            ctx.exception.close()

            bad_req = urllib.request.Request(base_url + "/wrongtoken/msync/mediaChanges", data=b"{}", method="POST")
            with self.assertRaises(urllib.error.HTTPError) as ctx2:
                opener.open(bad_req, timeout=5)
            self.assertEqual(ctx2.exception.code, 403)
            ctx2.exception.close()

    def test_upload_only_media_proxy_rejects_oversized_and_untrusted_upstream(self) -> None:
        with self.assertRaises(ValueError):
            with ocr_server._upload_only_media_proxy("http://evil.example.com/"):
                pass

        opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
        with ocr_server._upload_only_media_proxy("https://sync.ankiweb.net/") as proxy_url:
            req = urllib.request.Request(
                proxy_url + "msync/begin",
                data=b"x",
                headers={"Content-Length": str(64 * 1024 * 1024)},
                method="POST",
            )
            with self.assertRaises(urllib.error.HTTPError) as ctx:
                opener.open(req, timeout=5)
            self.assertEqual(ctx.exception.code, 413)
            ctx.exception.close()

    def test_validate_ankiconnect_url_ssrf_controls(self) -> None:
        for fn in (ocr_server.validate_ankiconnect_url, anki_dialog.validate_ankiconnect_url):
            self.assertTrue(fn("http://127.0.0.1:8765")[0])
            self.assertTrue(fn("http://localhost:8765")[0])
            self.assertTrue(fn("https://anki.example.com:8765")[0])
            self.assertFalse(fn("http://169.254.169.254/latest")[0])
            self.assertFalse(fn("http://example.com:8765")[0])
            self.assertFalse(fn("file:///etc/passwd")[0])
            self.assertFalse(fn("http://user:pass@127.0.0.1:8765")[0])

    def test_git_updater_toctou_and_url_and_ref_validation(self) -> None:
        if shutil.which("git") is None:
            self.skipTest("git not available")
        with tempfile.TemporaryDirectory() as td:
            bare = os.path.join(td, "remote.git")
            work = os.path.join(td, "work")
            clone = os.path.join(td, "clone")
            subprocess.run(["git", "init", "--bare", bare], check=True, capture_output=True)
            subprocess.run(["git", "clone", bare, work], check=True, capture_output=True)
            subprocess.run(["git", "config", "user.email", "t@e.com"], cwd=work, check=True, capture_output=True)
            subprocess.run(["git", "config", "user.name", "T"], cwd=work, check=True, capture_output=True)
            with open(os.path.join(work, "a.txt"), "w", encoding="utf-8") as f:
                f.write("v1\n")
            subprocess.run(["git", "add", "."], cwd=work, check=True, capture_output=True)
            subprocess.run(["git", "commit", "-m", "v1"], cwd=work, check=True, capture_output=True)
            subprocess.run(["git", "push", "-u", "origin", "HEAD"], cwd=work, check=True, capture_output=True)
            subprocess.run(["git", "clone", bare, clone], check=True, capture_output=True)

            # Commit v2 (reviewed)
            with open(os.path.join(work, "a.txt"), "w", encoding="utf-8") as f:
                f.write("v2\n")
            subprocess.run(["git", "add", "."], cwd=work, check=True, capture_output=True)
            subprocess.run(["git", "commit", "-m", "v2"], cwd=work, check=True, capture_output=True)
            subprocess.run(["git", "push"], cwd=work, check=True, capture_output=True)
            st = git_updater.check_for_updates(clone, fetch=True)
            self.assertTrue(st.ok)
            self.assertRegex(st.remote_full_commit, r"^[0-9a-fA-F]{40}$")

            # Commit v3 pushed AFTER check_for_updates (unreviewed)
            with open(os.path.join(work, "a.txt"), "w", encoding="utf-8") as f:
                f.write("v3\n")
            subprocess.run(["git", "add", "."], cwd=work, check=True, capture_output=True)
            subprocess.run(["git", "commit", "-m", "v3"], cwd=work, check=True, capture_output=True)
            subprocess.run(["git", "push"], cwd=work, check=True, capture_output=True)

            res = git_updater.apply_updates(clone, status=st)
            self.assertTrue(res.ok)
            with open(os.path.join(clone, "a.txt"), "r", encoding="utf-8") as f:
                self.assertEqual(f.read().strip(), "v2")

            # Insecure http:// remote rejected
            subprocess.run(["git", "remote", "set-url", "origin", "http://example.com/repo.git"], cwd=clone, check=True, capture_output=True)
            bad_st = git_updater.check_for_updates(clone, fetch=False)
            self.assertFalse(bad_st.ok)
            self.assertFalse(git_updater._is_safe_ref_name("--upload-pack=evil"))

    def test_dict_updater_bounds_and_pypi_host_check(self) -> None:
        fake_resp = mock.MagicMock()
        fake_resp.__enter__.return_value = fake_resp
        fake_resp.geturl.return_value = "https://example.com/big"
        fake_resp.read.return_value = b"A" * 2048
        with mock.patch.object(dict_updater._HTTPS_OPENER, "open", return_value=fake_resp):
            with self.assertRaises(RuntimeError):
                dict_updater._http_get_bytes("https://example.com/big", max_bytes=1024)

        bad_meta = json.dumps({
            "info": {"version": "1.0"},
            "urls": [{
                "packagetype": "sdist",
                "url": "https://evil.example.com/jamdict-data.tar.gz",
                "filename": "jamdict-data-1.0.tar.gz",
                "digests": {"sha256": "a" * 64},
            }],
        }).encode("utf-8")
        with mock.patch("dict_updater._http_get_bytes", return_value=bad_meta):
            with tempfile.TemporaryDirectory() as td:
                with self.assertRaises(RuntimeError):
                    dict_updater._update_jamdict(td)

    def test_psk_store_device_id_collision_does_not_overwrite(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            st0 = psk_store.load_or_init_store(td)
            p1 = st0["pending_psk"]
            _, p2, d1 = psk_store.claim_pairing_psk(td, p1, "3ds_hw_1", "My3DS", "N3DS")
            self.assertEqual(d1["device_id"], "3ds_hw_1")
            _, _, d2 = psk_store.claim_pairing_psk(td, p2, "3ds_hw_1", "Attacker", "N3DS")
            self.assertNotEqual(d2["device_id"], "3ds_hw_1")
            self.assertTrue(psk_store.is_psk_valid(td, p1))
            self.assertTrue(psk_store.is_psk_valid(td, p2))

    def test_japanese_word_meta_long_input_no_blowup(self) -> None:
        analyzer = japanese_word_meta.JapaneseWordMetaAnalyzer()
        t0 = time.monotonic()
        res = analyzer.classify_reading_type("日" * 30, "にち" * 30)
        elapsed = time.monotonic() - t0
        self.assertEqual(res, "")
        self.assertLess(elapsed, 0.2)

    def test_ocr_launcher_find_system_python_ignores_cwd(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            rogue = os.path.join(td, "python.exe")
            with open(rogue, "wb") as f:
                f.write(b"MZ")
            old_cwd = os.getcwd()
            try:
                os.chdir(td)
                with mock.patch.object(sys, "frozen", True, create=True), \
                     mock.patch.dict(os.environ, {"PYTHON_EXECUTABLE": rogue, "PATH": td}):
                    found = ocr_launcher.find_system_python()
                self.assertNotEqual(os.path.normcase(found), os.path.normcase(rogue))
            finally:
                os.chdir(old_cwd)


class TestPskStorePermissions(unittest.TestCase):
    def test_apply_restricted_permissions_logs_warning_on_failure(self) -> None:
        with tempfile.NamedTemporaryFile(delete=False) as tf:
            path = tf.name
        try:
            if os.name == "nt":
                fake_res = subprocess.CompletedProcess(args=["icacls"], returncode=5, stdout="", stderr="Access is denied.")
                with mock.patch("psk_store.subprocess.run", return_value=fake_res), \
                     self.assertLogs("3ds_ocr_psk", level="WARNING") as cm:
                    ok = psk_store.apply_restricted_permissions(path)
                self.assertFalse(ok)
                self.assertTrue(any("icacls exit 5" in m for m in cm.output))
            else:
                with mock.patch("psk_store.os.chmod", side_effect=PermissionError("denied")), \
                     self.assertLogs("3ds_ocr_psk", level="WARNING") as cm:
                    ok = psk_store.apply_restricted_permissions(path)
                self.assertFalse(ok)
                self.assertTrue(any("Failed to restrict permissions" in m for m in cm.output))
        finally:
            try:
                os.remove(path)
            except OSError:
                pass


if __name__ == "__main__":
    unittest.main()
