"""Run actual natural_voice.c on synthetic voices through a TinyCC x64 DLL.

Requires numpy/scipy. These checks establish signal processing properties,
not subjective naturalness or ESP32 scheduling performance.
"""

import argparse
import ctypes as c
import json
import math
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

import numpy as np
from scipy.linalg import solve_toeplitz
from scipy.signal import correlate, lfilter, resample_poly

RATE = 48000
BLOCK = 480
LATENCY = 1920


class Stats(c.Structure):
    _fields_ = [("input_f0_hz", c.c_float), ("voicing_confidence", c.c_float),
                ("voiced", c.c_bool), ("last_us", c.c_uint32), ("max_us", c.c_uint32)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tcc", default=shutil.which("tcc") or str(
        Path(tempfile.gettempdir()) / "diy_mic_processing_verify" / "tcc" / "tcc.exe"))
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    project = Path(__file__).resolve().parents[1]
    temporary = Path(tempfile.mkdtemp(prefix="diy_natural_voice_"))
    (temporary / "math.h").write_text(
        "#pragma once\n#include <float.h>\n"
        "#define isfinite(x) (((x)<=FLT_MAX)&&((x)>=-FLT_MAX))\n"
        "float powf(float,float);\nfloat cosf(float);\n"
        "float fminf(float,float);\nfloat fmaxf(float,float);\n"
        "static inline float fabsf(float x) {return x < 0 ? -x : x;}\n")
    (temporary / "esp_timer.h").write_text("#pragma once\n#include <stdint.h>\nint64_t esp_timer_get_time(void);\n")
    (temporary / "ucrt.def").write_text("LIBRARY ucrtbase.dll\nEXPORTS\npowf\ncosf\nfminf\nfmaxf\n")
    library_path = temporary / "natural_voice.dll"
    compilation = subprocess.run([
        args.tcc, "-shared", "-I", str(temporary), "-I", str(project / "main"),
        str(project / "main" / "natural_voice.c"), str(project / "tools" / "test_natural_voice_host.c"),
        str(temporary / "ucrt.def"), "-o", str(library_path),
    ], capture_output=True, text=True)
    if compilation.returncode:
        raise SystemExit(compilation.stderr or compilation.stdout)
    library = c.CDLL(str(library_path))
    pointer = c.POINTER(c.c_int16)
    library.test_process.argtypes = [pointer, c.c_size_t, c.c_float, c.c_float, c.c_int]
    library.test_stats.argtypes = [c.POINTER(Stats)]
    library.test_process.restype = library.test_reset.restype = library.test_stats.restype = None
    checks = []

    def check(name, passed, **metrics):
        checks.append(dict(name=name, passed=bool(passed), **metrics))

    def process(samples, pitch=0, formant=0, enabled=True, reset=True):
        if reset:
            library.test_reset()
        output = np.asarray(samples, dtype=np.int16).copy()
        timings = []
        for offset in range(0, len(output), BLOCK):
            part = output[offset:offset + BLOCK]
            started = time.perf_counter_ns()
            library.test_process(part.ctypes.data_as(pointer), len(part), pitch, formant, enabled)
            timings.append((time.perf_counter_ns() - started) / 1000)
        stats = Stats()
        library.test_stats(c.byref(stats))
        return output, stats, timings

    def vowel(f0, seconds=3):
        excitation = np.zeros(round(seconds * RATE))
        phase = np.arange(len(excitation)) * f0 / RATE
        excitation[1:] = (np.floor(phase[1:]) != np.floor(phase[:-1])).astype(float)
        values = excitation
        for frequency, bandwidth in ((700, 100), (1200, 130), (2500, 200)):
            radius = math.exp(-math.pi * bandwidth / RATE)
            values = lfilter([1 - radius], [1, -2 * radius * math.cos(2 * math.pi * frequency / RATE),
                                          radius * radius], values)
        return np.rint(values * (14000 / np.max(np.abs(values)))).astype(np.int16)

    def f0(values):
        values = resample_poly(np.asarray(values, dtype=float), 1, 6)
        result = []
        for offset in range(0, len(values) - 400, 160):
            frame = values[offset:offset + 400]
            difference = np.array([np.sum((frame[:160] - frame[lag:lag + 160]) ** 2)
                                   for lag in range(1, 116)])
            normalized = difference * np.arange(1, 116) / np.maximum(np.cumsum(difference), 1e-12)
            lag = 20
            while lag < 114:
                if normalized[lag - 1] < .2:
                    while lag < 114 and normalized[lag] < normalized[lag - 1]:
                        lag += 1
                    result.append(8000 / lag)
                    break
                lag += 1
        return float(np.median(result)) if result else 0.0

    def formants(values):
        values = resample_poly(np.asarray(values, dtype=float), 1, 3)
        values -= values.mean()
        # Twelve poles resolve the three resonances plus the windowed excitation.
        autocorrelation = correlate(values, values, method="fft")[len(values) - 1:len(values) + 12]
        coefficients = np.r_[1, solve_toeplitz(autocorrelation[:-1], -autocorrelation[1:])]
        roots = np.roots(coefficients)
        candidates = []
        for root in roots:
            frequency = np.angle(root) * 16000 / (2 * math.pi)
            bandwidth = -math.log(abs(root)) * 16000 / math.pi
            if frequency > 300 and frequency < 3500 and bandwidth > 0 and bandwidth < 1000:
                candidates.append(frequency)
        return [float(min(candidates, key=lambda value: abs(value - expected)))
                for expected in (700, 1200, 2500)] if candidates else [0, 0, 0]

    rng = np.random.default_rng(612)
    noise = rng.integers(-8000, 8000, RATE * 2, dtype=np.int16)
    output, _, _ = process(noise, enabled=False)
    check("disabled_exact_bypass", np.array_equal(output, noise))
    output, stats, _ = process(noise, pitch=3.5, formant=1.5)
    check("unvoiced_40ms_exact_fallback", not stats.voiced and
          np.array_equal(output[RATE:], noise[RATE - LATENCY:-LATENCY]),
          confidence=stats.voicing_confidence)

    all_timings = []
    for fundamental in (120, 220):
        source = vowel(fundamental)
        baseline = source[RATE:]
        original_formants = formants(baseline)
        for pitch, formant in ((3.5, 0), (0, 1.5), (3.5, 1.5), (-3.5, -1.5)):
            output, stats, timings = process(source, pitch=pitch, formant=formant)
            all_timings.extend(timings)
            stable = output[RATE:]
            measured_f0 = f0(stable)
            expected_f0 = fundamental * 2 ** (pitch / 12)
            measured_formants = formants(stable)
            expected_formants = np.array(original_formants) * 2 ** (formant / 12)
            relative_error = np.abs(np.array(measured_formants) / expected_formants - 1)
            name = str(fundamental) + "_pitch" + str(pitch) + "_formant" + str(formant)
            check(name + "_f0", measured_f0 > 0 and abs(measured_f0 / expected_f0 - 1) < .03 and stats.voiced,
                  measured_f0=measured_f0, expected_f0=expected_f0,
                  detected_input_f0=float(stats.input_f0_hz), confidence=float(stats.voicing_confidence))
            check(name + "_formants", np.max(relative_error) < .12,
                  original=original_formants, measured=measured_formants,
                  expected=expected_formants.tolist(), relative_error=relative_error.tolist())

    # Low F0 with pitch down and formant up needs the widest output and source windows.
    for fundamental in (72, 120):
        source = vowel(fundamental, seconds=4)
        for pitch, formant in ((-24, 6), (24, -6), (-24, -6), (24, 6)):
            output, stats, timings = process(source, pitch=pitch, formant=formant)
            all_timings.extend(timings)
            stable = output[RATE:].astype(float)
            block_rms = np.sqrt(np.mean(stable.reshape(-1, BLOCK) ** 2, axis=1))
            # A strongly coloured voice can have a quiet fundamental. Check the
            # expected repeating period and its spectral line, rather than the loudest harmonic.
            target_hz = fundamental * 2 ** (pitch / 12)
            lag = round(RATE / target_hz)
            correlation = float(np.corrcoef(stable[lag:], stable[:-lag])[0, 1])
            spectrum = np.abs(np.fft.rfft(stable * np.hanning(len(stable))))
            frequencies = np.fft.rfftfreq(len(stable), 1 / RATE)
            target_band = np.abs(frequencies - target_hz) < max(1.0, 0.015 * target_hz)
            line_ratio = float(spectrum[target_band].max() / max(spectrum.max(), 1.0))
            check(f"extreme_continuous_{fundamental}_{pitch}_{formant}", stats.voiced and
                  block_rms.min() > 100 and np.max(np.abs(stable)) < 32000 and
                  correlation > 0.90 and line_ratio > 0.001,
                  minimum_block_rms=float(block_rms.min()), peak=float(np.max(np.abs(stable))),
                  target_hz=target_hz, period_correlation=correlation, target_line_ratio=line_ratio)

    process(source, pitch=3.5, formant=1.5)
    output, _, _ = process(noise, enabled=False, reset=False)
    check("exit_exact_bypass_after_10ms", np.array_equal(output[BLOCK:], noise[BLOCK:]))
    quiet = np.zeros(RATE * 3, dtype=np.int16)
    output, stats, _ = process(quiet, pitch=12, formant=-3)
    check("reset_silence_stable", np.count_nonzero(output) == 0 and not stats.voiced)

    # Actual microphone recordings exposed strong 2..10 Hz drift. Detection must
    # survive that drift when the separate user-selectable cleanup is disabled.
    source = vowel(120, seconds=4).astype(float) * (5000 / 14000)
    for drift_ratio in (1, 3):
        mixed = np.rint(source + 5000 * drift_ratio * np.sin(
            2 * math.pi * 5 * np.arange(len(source)) / RATE)).astype(np.int16)
        library.test_reset()
        voiced_decisions = []
        tracked_f0 = []
        for offset in range(0, len(mixed), BLOCK):
            part = mixed[offset:offset + BLOCK]
            library.test_process(part.ctypes.data_as(pointer), len(part), 3.5, 1.5, True)
            library.test_stats(c.byref(stats))
            if offset >= RATE:
                voiced_decisions.append(stats.voiced)
                if stats.voiced:
                    tracked_f0.append(stats.input_f0_hz)
        voiced_fraction = float(np.mean(voiced_decisions))
        median_f0 = float(np.median(tracked_f0)) if tracked_f0 else 0.0
        check("voiced_with_5hz_drift_" + str(drift_ratio), voiced_fraction > .95 and
              abs(median_f0 / 120 - 1) < .03,
              voiced_fraction=voiced_fraction, median_input_f0=median_f0)

    # Detector decisions must not move periodic processing into a preceding fricative.
    before = noise[:RATE // 2]
    voiced = vowel(120, seconds=.5)
    after = noise[:RATE // 2]
    utterance = np.r_[before, voiced, after]
    library.test_reset()
    output = utterance.copy()
    first_voiced = None
    for offset in range(0, len(output), BLOCK):
        part = output[offset:offset + BLOCK]
        library.test_process(part.ctypes.data_as(pointer), len(part), 3.5, 1.5, True)
        library.test_stats(c.byref(stats))
        if stats.voiced and first_voiced is None:
            first_voiced = offset + len(part)
    check("voicing_not_early_at_consonant_onset", first_voiced is not None and
          first_voiced >= len(before) + LATENCY,
          first_voiced_output_sample=first_voiced, earliest_expected=len(before) + LATENCY)
    tail_start = RATE + LATENCY + RATE // 10
    check("unvoiced_tail_exact_fallback", np.array_equal(output[tail_start:],
          utterance[tail_start - LATENCY:-LATENCY]))

    # Cross 2^24 source samples, where float absolute sample clocks lose precision.
    continuous = vowel(120)[RATE:RATE + 2400]
    library.test_reset()
    tail = np.zeros(RATE * 2, dtype=np.int16)
    for packet in range(7200):  # 360 seconds, streamed without a large allocation.
        current, stats, _ = process(continuous, pitch=3.5, formant=1.5, reset=False)
        if packet >= 7160:
            offset = (packet - 7160) * len(current)
            tail[offset:offset + len(current)] = current
    check("360_second_sample_clock_stability", stats.voiced and
          abs(f0(tail) / (120 * 2 ** (3.5 / 12)) - 1) < .03)
    report = dict(passed=all(item["passed"] for item in checks), checks=checks,
                  host_block_median_us=float(np.median(all_timings)),
                  host_block_p95_us=float(np.percentile(all_timings, 95)),
                  host_block_max_us=float(np.max(all_timings)),
                  note="Synthetic objective checks do not establish subjective naturalness or ESP32 timing.",
                  temporary_directory=str(temporary))
    result = json.dumps(report, ensure_ascii=False, indent=2)
    print(result)
    if args.output:
        args.output.write_text(result + "\n", encoding="utf8")
    raise SystemExit(0 if report["passed"] else 1)


if __name__ == "__main__":
    main()
