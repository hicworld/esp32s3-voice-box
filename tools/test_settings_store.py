"""Compile the real settings store with a mock NVS and run Windows host checks.

Run with Python and --tcc PATH when TinyCC is not on PATH. Build files live in TEMP.
The mock models commit failure without publishing pending data. Actual flash
power-loss guarantees belong to ESP-IDF NVS and are outside this host test.
"""

import argparse
import ctypes as c
import json
import math
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile


class Processing(c.Structure):
    _fields_ = [
        ("agc_enabled", c.c_bool), ("noise_enabled", c.c_bool),
        ("agc_target_dbfs", c.c_int), ("agc_max_gain_db", c.c_int),
        ("noise_threshold_dbfs", c.c_int), ("noise_attenuation_db", c.c_int),
    ]


class Settings(c.Structure):
    _fields_ = [
        ("mode", c.c_int), ("gain", c.c_float), ("muted", c.c_bool),
        ("pitch_semitones", c.c_float), ("robot_mix", c.c_float),
        ("tone_mode", c.c_int), ("echo_mix", c.c_float), ("tremolo_mix", c.c_float),
        ("formant_semitones", c.c_float), ("natural_voice", c.c_bool),
        ("processing", Processing), ("revision", c.c_uint32),
    ]


def example():
    return Settings(3, 3.75, True, -2.3, 0.625,
                    4, 0.45, 0.25, 1.7, True,
                    Processing(True, False, -27, 18, -57, 21), 987)


def legacy_audio_fields(value):
    return (value.mode, value.gain, value.muted, round(value.pitch_semitones, 5),
            value.robot_mix, value.processing.agc_enabled, value.processing.noise_enabled,
            value.processing.agc_target_dbfs, value.processing.agc_max_gain_db,
            value.processing.noise_threshold_dbfs, value.processing.noise_attenuation_db)


def v2_audio_fields(value):
    return legacy_audio_fields(value) + (value.tone_mode, value.echo_mix, value.tremolo_mix)


def audio_fields(value):
    return v2_audio_fields(value) + (round(value.formant_semitones, 5), value.natural_voice)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    default_tcc = shutil.which("tcc") or str(
        Path(tempfile.gettempdir()) / "diy_mic_processing_verify" / "tcc" / "tcc.exe")
    parser.add_argument("--tcc", default=default_tcc)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if not Path(args.tcc).is_file():
        parser.error("Supply the path to the TinyCC Windows x64 executable with --tcc")
    project = Path(__file__).resolve().parents[1]
    temporary = Path(tempfile.mkdtemp(prefix="diy_settings_store_"))
    if not (project / "main" / "natural_voice.h").is_file():
        # The codec only needs the settings layout, not audio-report statistics.
        (temporary / "natural_voice.h").write_text(
            "#pragma once\ntypedef struct { float unused; } natural_voice_stats_t;\n")
    (temporary / "esp_err.h").write_text(
        "#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL (-1)\n"
        "#define ESP_ERR_INVALID_ARG 0x102\n#define ESP_ERR_INVALID_VERSION 0x10A\n"
        "#define _Static_assert(condition,message) typedef char store_static_assert[(condition)?1:-1]\n")
    (temporary / "nvs.h").write_text(
        "#pragma once\n#include <stddef.h>\n#include <stdint.h>\n#include \"esp_err.h\"\n"
        "typedef uint32_t nvs_handle_t;\ntypedef enum {NVS_READONLY,NVS_READWRITE} nvs_open_mode_t;\n"
        "#define ESP_ERR_NVS_NOT_FOUND 0x1102\n#define ESP_ERR_NVS_INVALID_LENGTH 0x110C\n"
        "esp_err_t nvs_open(const char*,nvs_open_mode_t,nvs_handle_t*);\n"
        "esp_err_t nvs_get_blob(nvs_handle_t,const char*,void*,size_t*);\n"
        "esp_err_t nvs_set_blob(nvs_handle_t,const char*,const void*,size_t);\n"
        "esp_err_t nvs_commit(nvs_handle_t);\nvoid nvs_close(nvs_handle_t);\n")
    (temporary / "math.h").write_text(
        "#pragma once\n#include <float.h>\n"
        "#define isfinite(x) (((x)<=FLT_MAX)&&((x)>=-FLT_MAX))\n"
        "static inline float fabsf(float x) { return x < 0 ? -x : x; }\n")
    library_path = temporary / "settings_store.dll"
    compilation = subprocess.run([
        args.tcc, "-shared", "-I", str(temporary), "-I", str(project / "main"),
        str(project / "main" / "settings_store.c"),
        str(project / "tools" / "test_settings_store_mock.c"), "-o", str(library_path),
    ], capture_output=True, text=True)
    if compilation.returncode:
        raise SystemExit(compilation.stderr or compilation.stdout)
    library = c.CDLL(str(library_path))
    library.test_save.argtypes = library.test_load.argtypes = [c.POINTER(Settings)]
    library.test_mock_put.argtypes = [c.c_void_p, c.c_size_t]
    library.test_mock_copy.argtypes = [c.c_void_p, c.c_size_t]
    library.test_mock_copy.restype = library.test_settings_size.restype = c.c_size_t
    library.test_mock_counter.argtypes = [c.c_uint]
    library.test_mock_failures.argtypes = [c.c_int] * 4
    library.test_mock_resize_on_read.argtypes = [c.c_size_t]
    library.test_settings_offset.argtypes = [c.c_uint]
    library.test_settings_offset.restype = c.c_size_t
    checks = []

    def check(name, passed, **details):
        checks.append(dict(name=name, passed=bool(passed), **details))

    def blob():
        output = c.create_string_buffer(128)
        length = library.test_mock_copy(output, len(output))
        return output.raw[:length]

    def put(value):
        buffer = c.create_string_buffer(bytes(value))
        library.test_mock_put(buffer, len(value))

    def expect_unchanged_load(name, expected):
        target = example()
        before = bytes(target)
        result = library.test_load(c.byref(target))
        check(name, result == expected and bytes(target) == before,
              result=result, expected=expected)

    check("host_struct_layout", library.test_settings_size() == c.sizeof(Settings) and
          library.test_settings_offset(0) == Settings.formant_semitones.offset and
          library.test_settings_offset(1) == Settings.natural_voice.offset and
          library.test_settings_offset(2) == Settings.processing.offset)
    library.test_mock_reset()
    expect_unchanged_load("missing_namespace", 0x1102)
    library.test_mock_empty_namespace()
    expect_unchanged_load("missing_key_closes_handle", 0x1102)
    check("not_found_handle_balance", library.test_mock_counter(0) == library.test_mock_counter(1))

    source = example()
    check("save_all_fields", library.test_save(c.byref(source)) == 0)
    valid_blob = blob()
    target = Settings()
    target.revision = 77
    check("load_all_fields", library.test_load(c.byref(target)) == 0 and
          audio_fields(target) == audio_fields(source) and target.revision == 77)
    check("explicit_44_byte_v3_encoding", len(valid_blob) == 44 and valid_blob[:4] == b"DVCS" and
          struct.unpack_from("<HH", valid_blob, 4) == (3, 44) and
          struct.unpack_from("<hff", valid_blob, 10) == (-23, 3.75, 0.625) and
          struct.unpack_from("<HHff", valid_blob, 24) ==
          (4, 0, c.c_float(0.45).value, c.c_float(0.25).value) and
          valid_blob[36:40] == b"\x01\x00\x00\x00" and
          struct.unpack_from("<f", valid_blob, 40)[0] == c.c_float(1.7).value)
    source.revision += 1
    check("revision_not_persisted", library.test_save(c.byref(source)) == 0 and blob() == valid_blob)

    all_tenths = True
    for tenths in range(-240, 241):
        source = example()
        source.pitch_semitones = tenths / 10
        target = Settings()
        all_tenths &= library.test_save(c.byref(source)) == 0
        all_tenths &= library.test_load(c.byref(target)) == 0
        all_tenths &= math.isclose(target.pitch_semitones, tenths / 10, abs_tol=2e-6)
    check("all_481_v3_pitch_steps", all_tenths)

    flags_ok = True
    for flags in range(16):
        source = example()
        source.muted = bool(flags & 1)
        source.processing.agc_enabled = bool(flags & 2)
        source.processing.noise_enabled = bool(flags & 4)
        source.natural_voice = bool(flags & 8)
        target = Settings()
        flags_ok &= library.test_save(c.byref(source)) == 0
        flags_ok &= library.test_load(c.byref(target)) == 0
        flags_ok &= audio_fields(source) == audio_fields(target)
    check("all_boolean_combinations", flags_ok)

    presets_ok = True
    for mode, pitch in ((0, 0), (1, -4), (2, 4), (3, 1.7)):
        source = example()
        source.mode, source.pitch_semitones = mode, pitch
        presets_ok &= library.test_save(c.byref(source)) == 0
    check("canonical_mode_presets", presets_ok)

    corruptions = {
        "bad_magic": (0, b"X"), "wrong_version": (4, b"\x04\x00"),
        "bad_header_length": (6, b"\x19\x00"), "unknown_flag": (9, b"\x80"),
        "invalid_mode": (8, b"\xff"), "pitch_out_of_range": (10, struct.pack("<h", 241)),
        "gain_nan": (12, struct.pack("<f", float("nan"))),
        "gain_out_of_range": (12, struct.pack("<f", 17)),
        "robot_infinite": (16, struct.pack("<f", float("inf"))),
        "robot_out_of_range": (16, struct.pack("<f", 1.1)),
        "agc_target_out_of_range": (20, b"\xdb"), "agc_max_out_of_range": (21, b"\x19"),
        "noise_threshold_out_of_range": (22, b"\xe3"), "noise_attenuation_out_of_range": (23, b"\x19"),
        "preset_pitch_mismatch": (8, b"\x02"),
        "invalid_tone_mode": (24, struct.pack("<H", 5)),
        "reserved_low_nonzero": (26, b"\x01"), "reserved_high_nonzero": (27, b"\x01"),
        "echo_nan": (28, struct.pack("<f", float("nan"))),
        "echo_negative": (28, struct.pack("<f", -0.01)),
        "echo_out_of_range": (28, struct.pack("<f", 0.65001)),
        "tremolo_infinite": (32, struct.pack("<f", float("inf"))),
        "tremolo_negative": (32, struct.pack("<f", -0.01)),
        "tremolo_out_of_range": (32, struct.pack("<f", 0.35001)),
        "natural_unknown_flag": (36, b"\x02"),
        "natural_reserved_37": (37, b"\x01"),
        "natural_reserved_38": (38, b"\x01"),
        "natural_reserved_39": (39, b"\x01"),
        "formant_nan": (40, struct.pack("<f", float("nan"))),
        "formant_infinite": (40, struct.pack("<f", float("inf"))),
        "formant_below_range": (40, struct.pack("<f", -6.1)),
        "formant_above_range": (40, struct.pack("<f", 6.1)),
        "formant_noncanonical_step": (40, struct.pack("<f", 0.14)),
    }
    for name, (offset, replacement) in corruptions.items():
        value = bytearray(valid_blob)
        value[offset:offset + len(replacement)] = replacement
        put(value)
        expect_unchanged_load(name, 0x10A if name == "wrong_version" else 0x102)
    for name, value in (("truncated_blob", valid_blob[:-1]), ("oversized_blob", valid_blob + b"x")):
        put(value)
        expect_unchanged_load(name, 0x102)

    for field, value in (("gain", float("nan")), ("robot_mix", -0.1),
                         ("pitch_semitones", 0.14), ("mode", 99),
                         ("tone_mode", -1), ("echo_mix", float("inf")),
                         ("tremolo_mix", float("nan")), ("formant_semitones", float("nan"))):
        library.test_mock_reset()
        source = example()
        setattr(source, field, value)
        check("reject_save_" + field, library.test_save(c.byref(source)) == 0x102 and
              library.test_mock_counter(0) == 0)
    check("null_arguments", library.test_save(None) == 0x102 and library.test_load(None) == 0x102)

    fx_bounds = True
    for tone in range(5):
        for echo, tremolo in ((0, 0), (0.65, 0.35)):
            source = example()
            source.tone_mode, source.echo_mix, source.tremolo_mix = tone, echo, tremolo
            target = Settings()
            fx_bounds &= library.test_save(c.byref(source)) == 0
            fx_bounds &= library.test_load(c.byref(target)) == 0
            fx_bounds &= audio_fields(target) == audio_fields(source)
    check("all_tone_modes_and_inclusive_fx_bounds", fx_bounds)
    for name, field, value in (("tone_high", "tone_mode", 5),
                               ("echo_high", "echo_mix", 0.65001),
                               ("echo_low", "echo_mix", -0.01),
                               ("tremolo_high", "tremolo_mix", 0.35001),
                               ("tremolo_low", "tremolo_mix", -0.01),
                               ("pitch_high", "pitch_semitones", 24.1),
                               ("pitch_low", "pitch_semitones", -24.1),
                               ("formant_high", "formant_semitones", 6.1),
                               ("formant_low", "formant_semitones", -6.1),
                               ("formant_infinite", "formant_semitones", float("inf")),
                               ("formant_fractional_step", "formant_semitones", 0.14)):
        library.test_mock_reset()
        source = example()
        setattr(source, field, value)
        check("reject_save_" + name, library.test_save(c.byref(source)) == 0x102 and
              library.test_mock_counter(0) == 0)

    # Produced by the previous v1 C codec from the user's saved -4.3 / 5 / .12 profile.
    # Keeping literal bytes exercises backward compatibility independently of v3 saving.
    legacy_blob = bytes.fromhex("44564353010018000306d5ff0000a0408fc2f53dea0cd00c")
    library.test_mock_reset()
    put(legacy_blob)
    target = example()
    target.revision = 4321
    original_profile = Settings(3, 5, False, -4.3, 0.12, 0, 0, 0, 0, False,
                               Processing(True, True, -22, 12, -48, 12), 0)
    result = library.test_load(c.byref(target))
    check("v1_real_fixture_preserves_original_eleven_fields", result == 0 and
          legacy_audio_fields(target) == legacy_audio_fields(original_profile))
    check("v1_migration_zeroes_new_effects_and_preserves_revision", result == 0 and
          (target.tone_mode, target.echo_mix, target.tremolo_mix) == (0, 0, 0) and
          target.formant_semitones == 0 and not target.natural_voice and
          target.revision == 4321)
    check("v1_load_does_not_rewrite_record", blob() == legacy_blob and
          library.test_mock_counter(3) == 0 and library.test_mock_counter(4) == 0)
    target.gain = 5.5
    check("v1_next_changed_save_uses_v3", library.test_save(c.byref(target)) == 0 and
          len(blob()) == 44 and struct.unpack_from("<HH", blob(), 4) == (3, 44) and
          blob()[24:] == bytes(20))
    legacy_steps = True
    for tenths in range(-60, 61):
        value = bytearray(legacy_blob)
        struct.pack_into("<h", value, 10, tenths)
        put(value)
        target = Settings()
        legacy_steps &= library.test_load(c.byref(target)) == 0
        legacy_steps &= math.isclose(target.pitch_semitones, tenths / 10, abs_tol=1e-6)
    check("all_121_legacy_pitch_steps", legacy_steps)
    legacy_corruptions = {
        "v1_pitch_above_legacy_range": (10, struct.pack("<h", 61)),
        "v1_pitch_below_legacy_range": (10, struct.pack("<h", -61)),
        "v1_unknown_flag": (9, b"\x80"),
        "v1_gain_nan": (12, struct.pack("<f", float("nan"))),
        "v1_robot_out_of_range": (16, struct.pack("<f", 1.1)),
        "v1_agc_target_out_of_range": (20, b"\xdb"),
        "v1_noise_threshold_out_of_range": (22, b"\xe3"),
        "v1_bad_header_length": (6, struct.pack("<H", 36)),
        "v1_record_claiming_v2": (4, struct.pack("<H", 2)),
        "v1_future_version": (4, struct.pack("<H", 4)),
    }
    for name, (offset, replacement) in legacy_corruptions.items():
        value = bytearray(legacy_blob)
        value[offset:offset + len(replacement)] = replacement
        put(value)
        expect_unchanged_load(name, 0x10A if name == "v1_future_version" else 0x102)
    value = bytearray(valid_blob)
    struct.pack_into("<H", value, 4, 1)
    put(value)
    expect_unchanged_load("v3_sized_record_claiming_v1", 0x102)

    # Captured from the previous v2 C codec with all three v2 effects nonzero.
    v2_blob = bytes.fromhex(
        "44564353020024000303e9ff000070400000203fe512c715040000006666e63e0000803e")
    library.test_mock_reset()
    put(v2_blob)
    target = example()
    target.revision = 5678
    old_v2_profile = example()
    old_v2_profile.formant_semitones = 0
    old_v2_profile.natural_voice = False
    result = library.test_load(c.byref(target))
    check("v2_real_fixture_preserves_original_fourteen_fields", result == 0 and
          v2_audio_fields(target) == v2_audio_fields(old_v2_profile))
    check("v2_migration_defaults_natural_off_formant_zero", result == 0 and
          target.formant_semitones == 0 and not target.natural_voice and target.revision == 5678)
    check("v2_load_does_not_rewrite_record", blob() == v2_blob and
          library.test_mock_counter(3) == 0 and library.test_mock_counter(4) == 0)
    target.echo_mix = 0.4
    check("v2_next_changed_save_uses_v3", library.test_save(c.byref(target)) == 0 and
          len(blob()) == 44 and struct.unpack_from("<HH", blob(), 4) == (3, 44) and
          blob()[36:] == bytes(8))
    v2_steps = True
    for tenths in range(-120, 121):
        value = bytearray(v2_blob)
        struct.pack_into("<h", value, 10, tenths)
        put(value)
        target = Settings()
        v2_steps &= library.test_load(c.byref(target)) == 0
        v2_steps &= math.isclose(target.pitch_semitones, tenths / 10, abs_tol=1e-6)
    check("all_241_v2_legacy_pitch_steps", v2_steps)
    for name, offset, replacement in (
            ("v2_pitch_above_range", 10, struct.pack("<h", 121)),
            ("v2_reserved_nonzero", 26, b"\x01"),
            ("v2_invalid_tone", 24, struct.pack("<H", 5)),
            ("v2_echo_infinite", 28, struct.pack("<f", float("inf"))),
            ("v2_tremolo_above_range", 32, struct.pack("<f", 0.36)),
            ("v2_record_claiming_v3", 4, struct.pack("<H", 3)),
            ("v2_future_version", 4, struct.pack("<H", 4))):
        value = bytearray(v2_blob)
        value[offset:offset + len(replacement)] = replacement
        put(value)
        expect_unchanged_load(name, 0x10A if name == "v2_future_version" else 0x102)
    put(v2_blob + b"x")
    expect_unchanged_load("v2_unexpected_trailing_byte", 0x102)

    formant_steps = True
    for enabled in (False, True):
        for tenths in range(-60, 61):
            source = example()
            source.formant_semitones = tenths / 10
            source.natural_voice = enabled
            target = Settings()
            formant_steps &= library.test_save(c.byref(source)) == 0
            formant_steps &= library.test_load(c.byref(target)) == 0
            formant_steps &= audio_fields(source) == audio_fields(target)
    check("all_121_formant_steps_with_natural_on_and_off", formant_steps)

    for name, record, replacement_size in (("read_grows_between_calls", legacy_blob, 44),
                                           ("read_shrinks_between_calls", valid_blob, 24),
                                           ("v2_read_grows_between_calls", v2_blob, 44),
                                           ("v3_read_shrinks_to_v2", valid_blob, 36)):
        library.test_mock_reset()
        put(record)
        library.test_mock_resize_on_read(replacement_size)
        expect_unchanged_load(name, 0x102)
        check(name + "_handle_closed", library.test_mock_counter(0) == library.test_mock_counter(1))

    for name, failures, expected_commits in (
            ("set_failure", (0, -1, 0, 0), 0),
            ("commit_failure", (0, 0, -1, 0), 1)):
        library.test_mock_reset()
        put(valid_blob)
        library.test_mock_failures(*failures)
        source = example()
        source.gain = 12
        result = library.test_save(c.byref(source))
        check(name, result == -1 and blob() == valid_blob and
              library.test_mock_counter(0) == library.test_mock_counter(1) and
              library.test_mock_counter(4) == expected_commits)

    for failed_call in (1, 2):
        library.test_mock_reset()
        put(valid_blob)
        library.test_mock_failures(0, 0, 0, failed_call)
        expect_unchanged_load("read_failure_" + str(failed_call), -1)
        check("read_failure_close_" + str(failed_call),
              library.test_mock_counter(0) == library.test_mock_counter(1))
    library.test_mock_reset()
    library.test_mock_failures(-1, 0, 0, 0)
    expect_unchanged_load("open_failure", -1)
    check("open_failure_no_invalid_close", library.test_mock_counter(1) == 0 and
          library.test_save(c.byref(example())) == -1)

    report = dict(passed=all(item["passed"] for item in checks), checks=checks,
                  compiler=str(args.tcc), temporary_directory=str(temporary))
    output = json.dumps(report, ensure_ascii=False, indent=2)
    print(output)
    if args.output:
        args.output.write_text(output + "\n", encoding="utf-8")
    raise SystemExit(0 if report["passed"] else 1)


if __name__ == "__main__":
    main()
