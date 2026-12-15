"""Validate the actual DSP C through a TinyCC x64 DLL, without a board.

Requires Python/numpy and portable Windows x64 TinyCC. --output saves the report.
Temporary headers only provide platform math declarations, no DSP replacement.
Host timings describe this computer and do not predict ESP32 callback deadlines.
"""

import argparse
import ctypes as c
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

import numpy as np

RATE = 48000
BLOCK = 480
DELAY = 14400


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tcc", default=shutil.which("tcc") or str(
        Path(tempfile.gettempdir()) / "diy_mic_processing_verify" / "tcc" / "tcc.exe"))
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if not Path(args.tcc).is_file():
        parser.error("Supply the TinyCC Windows x64 executable with --tcc")
    project = Path(__file__).resolve().parents[1]
    temporary = Path(tempfile.mkdtemp(prefix="diy_voice_presets_"))
    (temporary / "math.h").write_text(
        "#pragma once\n#include <float.h>\n"
        "#define isfinite(x) (((x)<=FLT_MAX)&&((x)>=-FLT_MAX))\n"
        "float powf(float,float);\n")
    (temporary / "ucrt.def").write_text("LIBRARY ucrtbase.dll\nEXPORTS\npowf\n")
    library_path = temporary / "voice_effect.dll"
    compilation = subprocess.run([
        args.tcc, "-shared", "-I", str(temporary), "-I", str(project / "main"),
        str(project / "main" / "voice_effect.c"),
        str(project / "tools" / "test_voice_presets_dsp_host.c"),
        str(temporary / "ucrt.def"), "-o", str(library_path),
    ], capture_output=True, text=True)
    if compilation.returncode:
        raise SystemExit(compilation.stderr or compilation.stdout)
    library = c.CDLL(str(library_path))
    pointer = c.POINTER(c.c_int16)
    library.test_full.argtypes = [pointer, c.c_size_t, c.c_float, c.c_float,
                                  c.c_int, c.c_float, c.c_float]
    library.test_tuned.argtypes = [pointer, c.c_size_t, c.c_float, c.c_float]
    library.test_legacy.argtypes = [pointer, c.c_size_t, c.c_int]
    for name in ("test_full", "test_tuned", "test_legacy", "test_reset"):
        getattr(library, name).restype = None
    checks = []

    def check(name, passed, **measurements):
        checks.append(dict(name=name, passed=bool(passed), **measurements))

    def process(samples, pitch=0, robot=0, tone=0, echo=0, tremolo=0,
                reset=True, entry="full", block=BLOCK):
        if reset:
            library.test_reset()
        output = np.asarray(samples, dtype=np.int16).copy()
        for offset in range(0, len(output), block):
            part = output[offset:offset + block]
            data = part.ctypes.data_as(pointer)
            if entry == "full":
                library.test_full(data, len(part), pitch, robot, tone, echo, tremolo)
            elif entry == "tuned":
                library.test_tuned(data, len(part), pitch, robot)
            else:
                library.test_legacy(data, len(part), tone)
        return output

    def sine(frequency, amplitude=12000, seconds=2):
        return np.rint(amplitude * np.sin(2 * np.pi * frequency *
                       np.arange(round(seconds * RATE)) / RATE)).astype(np.int16)

    def rms(values):
        values = np.asarray(values, dtype=float)
        return float(np.sqrt(np.mean(values * values)))

    def spectrum(values):
        values = np.asarray(values, dtype=float)
        window = np.hanning(len(values))
        amplitude = np.abs(np.fft.rfft(values * window)) * 2 / window.sum()
        frequencies = np.fft.rfftfreq(len(values), 1 / RATE)
        return frequencies, amplitude

    def peak_near(values, center, width=3):
        frequencies, amplitude = spectrum(values)
        selected = np.flatnonzero(np.abs(frequencies - center) <= width)
        index = selected[np.argmax(amplitude[selected])]
        return float(frequencies[index]), float(amplitude[index])

    random = np.random.default_rng(125).integers(-32768, 32768, 4097, dtype=np.int16)
    check("fresh_exact_pcm_bypass", np.array_equal(process(random), random))
    signal = sine(1000, seconds=2.5)
    for pitch in (-24, -12, -6, -4, -2.3, 0, 1.7, 4, 6, 12, 24):
        output = process(signal, pitch=pitch)
        frequencies, amplitude = spectrum(output[-RATE * 2:])
        index = np.argmax(amplitude)
        frequency = float(frequencies[index])
        expected = 1000 * 2 ** (pitch / 12)
        check("pitch_" + str(pitch), abs(frequency - expected) < 3,
              measured_hz=frequency, expected_hz=expected)
    for mode, expected in ((0, 1000), (1, 1000 * 2 ** (-4 / 12)),
                           (2, 1000 * 2 ** (4 / 12))):
        output = process(signal, tone=mode, entry="legacy")
        frequency, _ = peak_near(output[-RATE:], expected)
        check("legacy_mode_" + str(mode), abs(frequency - expected) < 3)

    responses = {}
    for tone in range(5):
        responses[tone] = {}
        for frequency in (100, 1000, 8000):
            source = sine(frequency, seconds=1)
            output = process(source, tone=tone)
            responses[tone][frequency] = rms(output[RATE // 2:]) / rms(source[RATE // 2:])
        check("tone_" + str(tone) + "_no_steady_boost",
              max(responses[tone].values()) <= 1.001, gain=responses[tone])
    check("warm_reduces_highs", responses[1][8000] / responses[1][1000] < 0.4)
    check("bright_reduces_lows", responses[2][100] / responses[2][8000] < 0.6)
    check("radio_bandpass_response", responses[3][100] / responses[3][1000] < 0.15 and
          responses[3][8000] / responses[3][1000] < 0.3, gain=responses[3])
    check("thin_reduces_lows", responses[4][100] / responses[4][1000] < 0.4)

    # Settle controls first, then place a single impulse at an exact sample index.
    process(np.zeros(BLOCK, dtype=np.int16), echo=0.4)
    impulse = np.zeros(DELAY * 4 + 1, dtype=np.int16)
    impulse[0] = 24000
    output = process(impulse, echo=0.4, reset=False)
    expected_impulses = {0: 14400, DELAY: 7200, DELAY * 2: 1800,
                         DELAY * 3: 450, DELAY * 4: 112}
    positions = np.flatnonzero(output)
    check("echo_exact_300ms_delay_and_feedback", set(positions) == set(expected_impulses) and
          all(abs(int(output[index]) - expected) <= 1 for index, expected in expected_impulses.items()),
          actual={str(index): int(output[index]) for index in positions})
    constant = np.full(RATE * 3, 32767, dtype=np.int16)
    output = process(constant, echo=0.65)
    check("echo_normalized_fullscale_stability", output.min() >= 0 and output.max() <= 32767 and
          rms(output[-RATE:]) > 32000, final_rms=rms(output[-RATE:]))

    source = sine(1000, seconds=3)
    output = process(source, tremolo=0.35)[-RATE * 2:]
    center, carrier = peak_near(output, 1000, 0.6)
    lower, lower_amplitude = peak_near(output, 995, 0.6)
    upper, upper_amplitude = peak_near(output, 1005, 0.6)
    expected_ratio = (0.35 / 4) / (1 - 0.35 / 2)
    check("tremolo_5hz_symmetric_sidebands", abs(lower - 995) < 0.6 and abs(upper - 1005) < 0.6 and
          abs(lower_amplitude / carrier - expected_ratio) < 0.015 and
          abs(upper_amplitude / carrier - expected_ratio) < 0.015,
          carrier_hz=center, lower_hz=lower, upper_hz=upper,
          lower_ratio=lower_amplitude / carrier, upper_ratio=upper_amplitude / carrier)
    output = process(source, robot=1)[-RATE * 2:]
    lower, lower_amplitude = peak_near(output, 910, 0.6)
    upper, upper_amplitude = peak_near(output, 1090, 0.6)
    _, residue = peak_near(output, 1000, 0.6)
    check("robot_90hz_sidebands_preserved", abs(lower - 910) < 0.6 and abs(upper - 1090) < 0.6 and
          min(lower_amplitude, upper_amplitude) > 1000 * max(residue, 0.001))

    for entry in ("full", "tuned", "legacy"):
        process(source, pitch=9, robot=0.8, tone=3, echo=0.6, tremolo=0.3)
        output = process(random, reset=False, entry=entry)
        check(entry + "_returns_exact_bypass_after_10ms", np.array_equal(output[BLOCK:], random[BLOCK:]))

    # All filters remain warm during natural tone, so a DC tone switch only fades gain.
    process(np.full(RATE, 10000, dtype=np.int16))
    transition = process(np.full(BLOCK, 10000, dtype=np.int16), tone=3, reset=False)
    differences = np.diff(np.r_[10000, transition.astype(int)])
    check("tone_switch_10ms_fade", np.max(np.abs(differences)) <= 22 and
          abs(int(transition[-1])) <= 2, maximum_sample_step=int(np.max(np.abs(differences))))
    returned = process(np.full(BLOCK * 2, 10000, dtype=np.int16), reset=False)
    check("tone_bypass_recovers_without_filter_reset", np.all(returned[BLOCK:] == 10000))

    for values in ((float("nan"), float("inf"), 99, -1, float("nan")),
                   (float("inf"), -1, -5, float("inf"), -0.2)):
        output = process(random, pitch=values[0], robot=values[1], tone=values[2],
                         echo=values[3], tremolo=values[4])
        check("invalid_controls_safe_" + str(len(checks)), np.array_equal(output, random))

    # A near-full-scale steady sinusoid must not wrap or grow through the FX chain.
    # Continue with silence while FX stay on to catch unstable filter/feedback states.
    extremes = sine(1000, amplitude=30000, seconds=2)
    for tone in range(5):
        output = process(extremes, pitch=24 if tone % 2 else -24, robot=1,
                         tone=tone, echo=0.65, tremolo=0.35)
        stable = output[-RATE:].astype(float)
        decay = process(np.zeros(RATE * 4, dtype=np.int16),
                        pitch=24 if tone % 2 else -24, robot=1, tone=tone,
                        echo=0.65, tremolo=0.35, reset=False)
        check("fullscale_max_fx_tone_" + str(tone), np.max(np.abs(stable)) <= 30002 and
              rms(stable) > 10 and np.count_nonzero(decay[-RATE:]) == 0,
              steady_peak=float(np.max(np.abs(stable))), tail_nonzero=int(np.count_nonzero(decay[-RATE:])))
    silence = process(np.zeros(RATE * 3, dtype=np.int16))
    check("reset_clears_all_echo_and_filter_history", np.count_nonzero(silence) == 0)

    block = sine(1000, seconds=0.01)
    process(block, pitch=12, robot=1, tone=3, echo=0.65, tremolo=0.35)
    durations = []
    for _ in range(1000):
        current = block.copy()
        started = time.perf_counter_ns()
        library.test_full(current.ctypes.data_as(pointer), len(current), 12, 1, 3, 0.65, 0.35)
        durations.append((time.perf_counter_ns() - started) / 1000)
    timings = dict(host_block_median_us=float(np.median(durations)),
                   host_block_p95_us=float(np.percentile(durations, 95)),
                   host_block_max_us=float(np.max(durations)),
                   note="Host TinyCC timings only; measure ESP32 dsp_us before claiming its deadline.")
    report = dict(passed=all(item["passed"] for item in checks), checks=checks,
                  timings=timings, compiler=str(args.tcc), temporary_directory=str(temporary))
    result = json.dumps(report, ensure_ascii=False, indent=2)
    print(result)
    if args.output:
        args.output.write_text(result + "\n", encoding="utf-8")
    raise SystemExit(0 if report["passed"] else 1)


if __name__ == "__main__":
    main()
