"""Execute the real DC filter as a host DLL and strictly compile it for ESP32-S3.

Requires NumPy and a Windows x64 TinyCC executable. All generated compiler
inputs, DLLs, objects and stack reports live in TEMP. No device is accessed.
"""

import argparse
import ctypes as c
import json
import math
from pathlib import Path
import shutil
import subprocess
import tempfile

import numpy as np


RATE = 48000
EXPECTED_COEFFICIENT = math.exp(-2 * math.pi * 30 / RATE)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tcc", default=shutil.which("tcc") or str(
        Path(tempfile.gettempdir()) / "diy_mic_processing_verify/tcc/tcc.exe"))
    parser.add_argument("--s3-gcc", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if not Path(args.tcc).is_file():
        parser.error("Supply a TinyCC executable with --tcc")
    if args.s3_gcc is None:
        compiler = shutil.which("xtensa-esp32s3-elf-gcc")
        args.s3_gcc = Path(compiler) if compiler else None
    project = Path(__file__).resolve().parents[1]
    source = project / "main/mic_dc_filter.c"
    temporary = Path(tempfile.mkdtemp(prefix="diy_mic_dc_filter_"))
    wrapper = temporary / "host_wrapper.c"
    wrapper.write_text(
        '#include <float.h>\n#include "mic_dc_filter.c"\n'
        '#define EXPORT __declspec(dllexport)\n'
        'EXPORT void test_reset(void) { mic_dc_filter_reset(); }\n'
        'EXPORT void test_run(int16_t *samples,size_t count) { mic_dc_filter_run(samples,count); }\n'
        'EXPORT float test_coefficient(void) { return COEFFICIENT; }\n'
        'EXPORT size_t test_state_bytes(void) { return sizeof(state); }\n'
        'EXPORT int test_state_finite(void) {\n'
        ' return state.first_previous_input <= FLT_MAX && state.first_previous_input >= -FLT_MAX &&\n'
        ' state.first_previous_output <= FLT_MAX && state.first_previous_output >= -FLT_MAX &&\n'
        ' state.second_previous_input <= FLT_MAX && state.second_previous_input >= -FLT_MAX &&\n'
        ' state.second_previous_output <= FLT_MAX && state.second_previous_output >= -FLT_MAX;\n}\n',
        encoding="utf-8")
    library_path = temporary / "mic_dc_filter.dll"
    host_command = [args.tcc, "-shared", "-Wall", "-Werror", "-I", str(source.parent),
                    str(wrapper), "-o", str(library_path)]
    compilation = subprocess.run(host_command, capture_output=True, text=True)
    if compilation.returncode:
        raise SystemExit(compilation.stderr or compilation.stdout)
    library = c.CDLL(str(library_path))
    pointer = c.POINTER(c.c_int16)
    library.test_run.argtypes = [pointer, c.c_size_t]
    library.test_run.restype = library.test_reset.restype = None
    library.test_coefficient.restype = c.c_float
    library.test_state_bytes.restype = c.c_size_t
    checks = []

    def check(name, passed, **details):
        checks.append({"name": name, "passed": bool(passed), **details})

    def process(values, chunks=None, reset=True):
        result = np.asarray(values, dtype=np.int16).copy()
        if reset:
            library.test_reset()
        offset, index = 0, 0
        while offset < len(result):
            count = min(chunks[index % len(chunks)] if chunks else len(result), len(result) - offset)
            library.test_run(c.cast(result.ctypes.data + 2 * offset, pointer), count)
            offset += count
            index += 1
        return result

    def rms(values):
        return float(np.sqrt(np.mean(np.asarray(values, dtype=float) ** 2)))

    def reference(values):
        coefficient = np.float32(EXPECTED_COEFFICIENT)
        previous_input = np.float32(values[0])
        first_output = second_input = second_output = np.float32(0)
        result = []
        for value in values:
            current = np.float32(value)
            first = np.float32(coefficient * np.float32(
                np.float32(first_output + current) - previous_input))
            second = np.float32(coefficient * np.float32(
                np.float32(second_output + first) - second_input))
            previous_input, first_output = current, first
            second_input, second_output = first, second
            result.append(max(-32768, min(32767, int(float(second)))))
        return np.asarray(result, dtype=np.int16)

    coefficient = library.test_coefficient()
    check("coefficient_matches_binary32_exponential", coefficient == c.c_float(EXPECTED_COEFFICIENT).value,
          expected_double=EXPECTED_COEFFICIENT, actual_binary32=coefficient)
    for value in (10000, -12000, -32768):
        output = process(np.full(RATE, value, dtype=np.int16))
        check("dc_no_startup_pop_" + str(value), np.count_nonzero(output) == 0,
              maximum_absolute_output=int(np.max(np.abs(output.astype(np.int32)))))
    zero = process(np.zeros(RATE, dtype=np.int16))
    check("zero_input_exact_zero", np.count_nonzero(zero) == 0)
    step = np.r_[np.zeros(RATE, dtype=np.int16), np.full(2 * RATE, 10000, dtype=np.int16)]
    output = process(step, [480])
    check("dc_step_settles_to_zero", np.count_nonzero(output[-RATE // 2:]) == 0 and
          library.test_state_finite(), transient_peak=int(np.max(np.abs(output.astype(np.int32)))))
    for frequency, threshold in ((5, -30), (120, -1), (1000, -0.1)):
        positions = np.arange(4 * RATE, dtype=float)
        sine = np.rint(12000 * np.sin(2 * np.pi * frequency * positions / RATE)).astype(np.int16)
        output = process(sine, [480])
        delta = 20 * math.log10(rms(output[RATE:]) / rms(sine[RATE:]))
        passed = delta < threshold if frequency == 5 else threshold < delta <= 0
        check("response_" + str(frequency) + "hz", passed, measured_gain_db=delta,
              required_gain_db_less_than=threshold if frequency == 5 else None,
              required_gain_db_greater_than=threshold if frequency != 5 else None)
    # A full-scale DC baseline followed by the opposite rail must exercise
    # saturation: a centered alternating signal alone need not exceed a rail.
    transients = np.r_[np.full(100, 32767, dtype=np.int16),
        np.full(100, -32768, dtype=np.int16), np.full(100, 32767, dtype=np.int16),
        np.tile(np.array([0, 32767, -32768, 0, -32768, 32767], dtype=np.int16), 200)]
    output = process(transients)
    expected = reference(transients)
    check("transients_saturate_without_wrap", np.array_equal(output, expected) and
          np.any(output == -32768) and np.any(output == 32767) and library.test_state_finite(),
          reference_maximum_error_pcm=int(np.max(np.abs(output.astype(np.int32) - expected.astype(np.int32)))),
          minimum_output=int(np.min(output)), maximum_output=int(np.max(output)))
    rng = np.random.default_rng(20261105)
    positions = np.arange(2 * RATE, dtype=float)
    signal = np.rint(10000 * np.sin(2 * np.pi * 5 * positions / RATE) +
                     7000 * np.sin(2 * np.pi * 120 * positions / RATE) +
                     rng.normal(0, 200, len(positions))).astype(np.int16)
    whole = process(signal)
    split = process(signal, [1, 7, 480, 37, 1024, 3, 193])
    check("arbitrary_chunk_boundaries_bit_exact", np.array_equal(whole, split))
    check("reset_reproduces_identical_output", np.array_equal(whole, process(signal)))
    prefix = process(signal[:1234])
    library.test_run(None, 480)
    library.test_run(None, 0)
    dummy = np.array([32767], dtype=np.int16)
    library.test_run(dummy.ctypes.data_as(pointer), 0)
    suffix = process(signal[1234:], reset=False)
    check("null_and_empty_calls_preserve_state", dummy[0] == 32767 and
          np.array_equal(np.r_[prefix, suffix], whole))
    process(rng.integers(-32768, 32768, RATE, dtype=np.int16), [1, 480, 1024])
    quiet = process(np.zeros(2 * RATE, dtype=np.int16), [480], reset=False)
    check("finite_state_and_zero_tail_after_fullscale_stress", library.test_state_finite() and
          np.count_nonzero(quiet[-RATE:]) == 0)

    cross_report = {"compiler": str(args.s3_gcc) if args.s3_gcc else None}
    if args.s3_gcc is None or not args.s3_gcc.is_file():
        check("s3_o2_strict_compile", False, error="Supply --s3-gcc for the required ESP32-S3 build")
    else:
        object_path = temporary / "mic_dc_filter_s3.o"
        cross_command = [str(args.s3_gcc), "-std=c11", "-O2", "-ffp-contract=off",
            "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wdouble-promotion",
            "-Wshadow", "-Wstrict-prototypes", "-Wmissing-prototypes", "-Wundef", "-Wformat=2",
            "-fstack-usage", "-Wstack-usage=256", "-Wframe-larger-than=256",
            "-I", str(source.parent), "-c", str(source), "-o", str(object_path)]
        cross = subprocess.run(cross_command, capture_output=True, text=True)
        cross_report.update(command=cross_command, returncode=cross.returncode,
                            stdout=cross.stdout, stderr=cross.stderr)
        check("s3_o2_strict_compile", cross.returncode == 0, returncode=cross.returncode,
              diagnostics=cross.stderr)
        stack_path = object_path.with_suffix(".su")
        if cross.returncode == 0 and stack_path.is_file():
            stack = stack_path.read_text(encoding="utf-8").splitlines()
            cross_report["stack_usage"] = stack
            sizes = [int(line.split("\t")[1]) for line in stack if "\t" in line]
            check("s3_stack_usage_at_most_256_bytes", len(sizes) == 2 and max(sizes) <= 256,
                  functions=stack)
            nm = args.s3_gcc.with_name("xtensa-esp32s3-elf-nm.exe")
            symbols = subprocess.run([str(nm), "-u", str(object_path)], capture_output=True, text=True)
            cross_report["undefined_symbols"] = symbols.stdout.splitlines()
            forbidden = ("malloc", "calloc", "realloc", "free", "sinf", "cosf", "expf", "powf")
            check("s3_no_allocation_or_trigonometric_calls", symbols.returncode == 0 and
                  not any(name in symbols.stdout for name in forbidden), symbols=symbols.stdout.splitlines())
        else:
            check("s3_stack_report_generated", False)

    report = {"passed": all(item["passed"] for item in checks), "checks": checks,
        "state_bytes": library.test_state_bytes(), "host_compile_command": host_command,
        "s3_o2_compile": cross_report, "temporary_directory": str(temporary),
        "limitations": ["Host execution verifies numerical behavior; no ESP32 runtime timing is measured."]}
    output = json.dumps(report, ensure_ascii=False, indent=2)
    print(output)
    if args.output:
        args.output.write_text(output + "\n", encoding="utf-8")
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
