"""Strict source-profile protocol tests; fixtures stay inside rep_player."""
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[1]
EXE = Path(os.environ.get("REP_VALIDATE_EXE", ROOT / "build" / "rep_validate.exe"))


def pack_rep(version=1.7, commands=None, resources=(), scenes=(), minor=6, version_bits=None, country=0):
    version_data = struct.pack("<I", version_bits) if version_bits is not None else struct.pack("<f", version)
    if version >= 1.4:
        header = b"\x0c" + struct.pack("<HB", minor,country) + bytes(125)
    else:
        header = b""
    commands = commands or {}
    dictionary = struct.pack("<I", len(commands))
    previous, largest = b"", -1
    for key, raw in sorted(commands.items(), key=lambda item: len(item[1])):
        size = len(raw)
        if size > largest:
            encoded, largest = raw, size
        else:
            if len(previous) < size:
                raise ValueError("fixture XOR predecessor shorter than command")
            encoded = bytes(a ^ b for a, b in zip(raw, previous))
        dictionary += struct.pack("<I", key) + struct.pack("<H" if version >= 1.5 else "<I", size) + encoded
        previous = raw
    dictionary += struct.pack("<I", len(resources))
    for resource in resources:
        if version >= 1.5:
            dictionary += bytes([resource is not None])
            if resource is None:
                continue
        raw = resource if isinstance(resource, bytes) else (resource or "").encode("ascii")
        dictionary += struct.pack("<H" if version >= 1.5 else "<I", len(raw)) + raw + b"\0"
    timeline = b"".join(struct.pack("<iI", stamp, 4 * len(ids)) + struct.pack("<" + "I" * len(ids), *ids)
                        + struct.pack("<I", len(aux)) + aux for stamp, ids, aux in scenes)
    payload = b"\1" + version_data + b"\0" + struct.pack("<I", len(header)) + header
    for chunk in (timeline, dictionary):
        encoded = zlib.compress(chunk)
        payload += struct.pack("<I", len(encoded)) + encoded
    return struct.pack("<II", zlib.crc32(payload), len(payload)) + payload


class ProtocolProfileTests(unittest.TestCase):
    def invoke(self, data, *flags):
        self.assertTrue(EXE.is_file(), "native validator must be built before protocol-profile tests")
        destination = ROOT / "validation" / "protocol_profiles"
        destination.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=destination) as folder:
            fixture = Path(folder) / "fixture.rep"
            fixture.write_bytes(data)
            return subprocess.run([str(EXE), "--dump", *flags, str(fixture)],
                                  capture_output=True, text=True, encoding="utf-8")

    def parsed(self, data, *flags):
        result = self.invoke(data, *flags)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def failed(self, data, *flags):
        result = self.invoke(data, *flags)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        return result.stderr

    def test_registered_18_preserves_real_float_bits_and_grid40(self):
        params = struct.pack("<iI6f", 2, 3, 4., 5., 120., 80., 0., 1.) + struct.pack("<2f", .75, 1.25)
        command = struct.pack("<II", 57, 0) + params + struct.pack("<QQII", 0, 0, 0, 0)
        row = self.parsed(pack_rep(1.8, {7: command}, resources=["grid.img"], scenes=[(0, [7], b"")]))
        self.assertEqual(row["version"], 1.8)
        self.assertEqual(row["version_bits"], "0x3fe66666")
        instruction = row["dictionary"][0]["instructions"][0]
        self.assertEqual(instruction["payload_bytes"], 68)
        self.assertEqual(instruction["native_hex"], params.hex())
        self.assertTrue(row["exact_eof"])

    def test_dnf_legacy_movie_without_layer_and_following_stop(self):
        movie = struct.pack("<II4xQii2fII4h", 23, 7, 0x100001234, -34, 5,
                            .9, .9, 255, 2, 0, 0, 800, 600)
        stop = struct.pack("<II4xQ", 24, 7, 0x100001234)
        for version in (1.5, 1.6):
            with self.subTest(version=version):
                data = pack_rep(version, {11: movie, 12: stop}, scenes=[(0, [11], b""), (33, [12], b"")])
                row = self.parsed(data, "--profile", "dnf-compatible")
                first = row["dictionary"][0]["instructions"]
                self.assertEqual([(i["opcode"], i["payload_bytes"], i["resource_id"]) for i in first],
                                 [(23, 48, 7)])
                self.assertEqual(row["opcode_counts"], {"23": 1, "24": 1})
                self.assertTrue(row["exact_eof"])
                for profile in ("dfo", "dnf-july"):
                    self.assertIn("opcode 23", self.failed(data, "--profile", profile))

    def test_movie_keeps_full_abi_and_rejects_truncation(self):
        movie = struct.pack("<I", 23) + bytes(48)
        full = movie + struct.pack("<II", 2, 0)
        for version in (1.5, 1.6, 1.7, 1.8):
            with self.subTest(version=version):
                row = self.parsed(pack_rep(version, {1: full}), "--profile", "dnf-compatible")
                self.assertEqual(row["dictionary"][0]["instructions"][0]["payload_bytes"], 56)
                self.assertIn("opcode 23", self.failed(pack_rep(version, {1: movie[:-1]}),
                                                       "--profile", "dnf-compatible"))
                if version >= 1.7:
                    self.assertIn("opcode 23", self.failed(pack_rep(version, {1: movie}),
                                                           "--profile", "dnf-compatible"))

    def test_dnf_19_exact_bits_and_standalone_state_record(self):
        flag = struct.pack("<IB", 66, 0)
        draw = struct.pack("<III", 3, 4, 0)
        data = pack_rep(1.9, {1: flag, 2: draw}, scenes=[(10, [1, 2], bytes(4))])
        row = self.parsed(data, "--profile", "dnf-compatible")
        self.assertEqual((row["version_bits"], row["version"]), ("0x3ff33333", 1.9))
        self.assertEqual((row["compatibility_ignored_references"], row["aux_bytes"]), (1, 4))
        self.assertTrue(row["exact_eof"])
        for profile in ("dnf-july", "dfo"):
            self.assertIn("unsupported REP version", self.failed(data, "--profile", profile))
        for bits in (0x3ff33332, 0x3ff33334, 0x40000000):
            self.assertIn("unsupported REP version", self.failed(pack_rep(1.9, version_bits=bits),
                                                                  "--profile", "dnf-compatible"))
        for raw, minor in ((flag, 7), (flag[:-1] + b"\1", 6), (flag + draw, 6), (flag[:-1], 6)):
            self.assertIn("opcode 66", self.failed(pack_rep(1.9, {1: raw}, minor=minor),
                                                   "--profile", "dnf-compatible"))

    def test_19_text_extension_preserves_position_zoom_and_next_opcode(self):
        text = struct.pack("<II", 48, 270) + bytes(44) + struct.pack("<IffB", 9, 243., 557., 1)
        tail = bytes(6)
        following = struct.pack("<I", 17)
        for version, suffix in ((1.8, b""), (1.9, tail)):
            row = self.parsed(pack_rep(version, {1: text + suffix + following}, scenes=[(0, [1], b"")]),
                              "--profile", "dnf-compatible")
            instructions = row["dictionary"][0]["instructions"]
            self.assertEqual([i["opcode"] for i in instructions], [48, 17])
            self.assertEqual(instructions[0]["payload_bytes"], 61 + len(suffix))
            self.assertEqual(bytes.fromhex(instructions[0]["native_hex"])[44:], text[56:])
        for suffix in (tail[:-1], tail[:-1] + b"\1"):
            self.assertIn("opcode 48", self.failed(pack_rep(1.9, {1: text + suffix}),
                                                   "--profile", "dnf-compatible"))

    def test_legacy_cache_draw_preserves_matching_blend_pop(self):
        for version, minor, header_size in ((1.5, 5, 76), (1.6, 6, 80)):
            with self.subTest(version=version):
                params = bytes(60) + struct.pack("<I", 39)
                cache = struct.pack("<I", 21) + bytes(header_size) + params
                wrapped = struct.pack("<III", 0, 0, 0) + cache + struct.pack("<I", 1)
                data = pack_rep(version, {1: wrapped}, scenes=[(0, [1], bytes(4))], minor=minor)
                row = self.parsed(data, "--profile", "dnf-compatible")
                instructions = row["dictionary"][0]["instructions"]
                self.assertEqual([i["opcode"] for i in instructions], [0, 21, 1])
                self.assertEqual(instructions[1]["params_hex"], params.hex())
                self.assertEqual((instructions[1]["payload_bytes"], row["aux_bytes"]), (header_size + 64, 4))
                # Standalone cache commands and strict profiles keep the 68-byte tail.
                strict = self.parsed(data, "--profile", "dnf-july")
                self.assertEqual(strict["opcode_counts"], {"0": 1, "21": 1})
                standalone = pack_rep(version, {1: cache + struct.pack("<I", 1)}, minor=minor)
                row = self.parsed(standalone, "--profile", "dnf-compatible")
                self.assertEqual(row["dictionary_opcode_counts"], {"21": 1})

    def test_default_profile_retains_legacy_dfo_codepage949(self):
        row = self.parsed(pack_rep(commands={7: struct.pack("<I", 22)}))
        self.assertIn("profile", row)
        self.assertEqual(row["profile"], "dfo")
        self.assertEqual(row["resource_codepage"], 949)
        self.assertEqual(row["dictionary"][0]["instructions"][0]["payload_bytes"], 0)

    def test_recorded_chinese_country_selects_gbk_with_either_client(self):
        raw="冰镇菠萝zzZ".encode("gbk")
        for profile in ("dfo","dnf-compatible"):
            row=self.parsed(pack_rep(resources=[raw],country=4),"--profile",profile)
            self.assertEqual(row["resource_codepage"],936)
            self.assertEqual(row["resources"],{"0":"冰镇菠萝zzZ"})
            self.assertEqual(row["resource_bytes_hex"],[raw.hex()])

    def test_explicit_codepage_overrides_recorded_country(self):
        raw="한글".encode("cp949")
        row=self.parsed(pack_rep(resources=[raw],country=4),"--codepage","949")
        self.assertEqual(row["resources"],{"0":"한글"})

    def test_cn22_fixed_word_is_preserved_instead_of_becoming_legal_opcode1(self):
        row = self.parsed(pack_rep(1.4, {7: struct.pack("<II", 22, 1)}, scenes=[(0, [7], b"")]), "--profile", "dnf-july")
        instructions = row["dictionary"][0]["instructions"]
        self.assertEqual(len(instructions), 1)
        self.assertEqual(instructions[0]["payload_bytes"], 4)
        self.assertEqual(instructions[0]["native_hex"], "01000000")
        self.assertEqual(row["profile"], "dnf-july")
        self.assertEqual(row["resource_codepage"], 0)

    def test_cn22_missing_fixed_word_is_not_accepted(self):
        error = self.failed(pack_rep(commands={7: struct.pack("<I", 22)}), "--profile", "dnf-july")
        self.assertIn("command 7", error)
        self.assertIn("opcode 22", error)

    def test_dfo22_does_not_swallow_unregistered_next_opcode(self):
        error = self.failed(pack_rep(commands={7: struct.pack("<II", 22, 53551)}), "--profile", "dfo")
        self.assertIn("opcode 53551", error)
        self.assertIn("byte 4", error)

    def test_cn25_retains_both_words_and_first_resource_reference(self):
        row = self.parsed(pack_rep(commands={7: struct.pack("<III", 25, 0, 53551)}, resources=["lookup.img"]), "--profile", "dnf-july")
        instruction = row["dictionary"][0]["instructions"][0]
        self.assertEqual(instruction["payload_bytes"], 8)
        self.assertEqual(instruction["native_hex"], "000000002fd10000")
        self.assertEqual(instruction["resource_id"], 0)

    def test_context_markers_are_selected_by_explicit_profile(self):
        data = pack_rep(commands={7: struct.pack("<3I", 38, 39, 40)})
        for profile, expected in (("dfo", False), ("dnf-july", True)):
            row = self.parsed(data, "--profile", profile)
            instructions = row["dictionary"][0]["instructions"]
            self.assertEqual([item["native_context_state"] for item in instructions], [expected] * 3)
            self.assertEqual([item["payload_bytes"] for item in instructions], [0] * 3)
            self.assertEqual([item["aux_bytes"] for item in instructions], [0] * 3)

    def test_structure_mode_preserves_non_ascii_bytes_without_forced_decode(self):
        data = pack_rep(resources=[b"\x81", b"a\0tail"])
        row = self.parsed(data, "--profile", "dfo", "--structural")
        self.assertFalse(row["resource_strings_decoded"])
        self.assertEqual(row["resource_bytes_hex"], ["81", "61007461696c"])
        self.assertTrue(row["exact_eof"])

    def test_explicit_codepage_decodes_utf8_and_preserves_original_resource_bytes(self):
        raw = "魔法.img".encode("utf-8")
        row = self.parsed(pack_rep(resources=[raw]), "--profile", "dnf-july", "--codepage", "65001")
        self.assertEqual(row["resource_codepage"], 65001)
        self.assertEqual(row["resources"], {"0": "魔法.img"})
        self.assertEqual(row["resource_bytes_hex"], [raw.hex()])

    def test_bad_explicit_utf8_is_rejected_without_replacement(self):
        error = self.failed(pack_rep(resources=[b"\x81"]), "--codepage", "65001")
        self.assertIn("resource string", error)
        self.assertIn("65001", error)

    def test_nearby_unregistered_float32_bits_do_not_match_registered_version(self):
        for bits in (0x3FD9999B, 0x3FE66667):
            error = self.failed(pack_rep(version_bits=bits))
            self.assertIn("unsupported REP version", error)

    def test_unknown66_and_movie48_fail_with_command_opcode_and_byte_context(self):
        cases = ((struct.pack("<IB", 66, 0), 66), (struct.pack("<I", 23) + bytes(48), 23))
        for raw, opcode in cases:
            error = self.failed(pack_rep(commands={18: raw}), "--profile", "dnf-july")
            self.assertIn("command 18", error)
            self.assertIn(f"opcode {opcode}", error)
            self.assertIn("byte 0", error)

    def test_source_profile_keeps_scene_aux_contract_and_duplicate_timestamp_order(self):
        command = struct.pack("<II", 22, 1) + struct.pack("<II", 3, 4) + struct.pack("<I", 0)
        data = pack_rep(commands={7: command}, resources=["draw.img"],
                        scenes=[(7, [7, 999, 7], struct.pack("<4h", 1, 2, 3, 4)), (7, [], b""), (-1, [], b"")])
        row = self.parsed(data, "--profile", "dnf-july")
        self.assertEqual((row["scenes"], row["references"], row["aux_bytes"]), (3, 3, 8))
        self.assertEqual(row["timestamps"], [7, 7, -1])
        self.assertEqual(row["opcode_counts"], {"3": 2, "22": 2})


if __name__ == "__main__":
    unittest.main()
