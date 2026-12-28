"""Can an Avatar VTX be received with 10 MS/s instead of 20? See README.md.

The signal is 19 MHz wide. At 10 MS/s each frequency f comes together with f - 10 MHz or f + 10 MHz. Two antennas give two
equations for these two unknowns, as long as the channels of the antennas differ. This finds the channels with the pilots,
then with everything that was sent, separates the two and writes the signal at 20 MS/s again for the normal decoder.

    fold.py half   <file>  recordings at 20 MS/s: drops every second sample, compares with all of them
    fold.py direct <file>  recordings at 10 MS/s
    fold.py raw    <file>  10 million words a second from the converters, two samples in each
"""
import argparse
import multiprocessing
import os
import re
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
FS = 10e6                       # of the recordings with overlap
UP = 22.4e6                     # of the VTX
FFT, PREFIX = 2048, 256
SYMBOL = FFT + PREFIX
# The spectrum of a symbol is taken so many samples before the end of its prefix, more at the end of a recording.
EARLY, EARLIEST = 64, 160
BURST = 50
SPACING = UP / FFT
CARRIERS = np.r_[-864:0, 1:865]
TAPS = np.arange(-16, 33) * 50e-9   # delays the channel may have
POINTS = {2: 2, 4: 4, 6: 8}         # levels of each axis


def tables(blocks):
    """Places and signs of the pilots in each symbol of a burst: for both halves of them."""
    text = subprocess.run([blocks, "pilots"], capture_output=True, text=True, check=True).stdout
    rows = [np.array(line.split(), dtype=int) for line in text.splitlines()]
    result = np.zeros((2, BURST, CARRIERS.size), dtype=np.float32)
    for symbol, row in enumerate(rows):
        for at, sign in row.reshape(-1, 2):
            result[CARRIERS[at] & 1, symbol, at] = sign
    # The half that one antenna sends changes from symbol to symbol, as in avatar_test_signal.cpp.
    first = np.array([(s // 2 % 3 != 2) if s % 2 == 0 else (s // 2 % 3 == 2) for s in range(BURST)], dtype=int)
    n = np.arange(BURST)
    return np.stack([result[first, n], result[1 - first, n]])


def antennas(words):
    """Samples of both antennas without their offset, from the format of the RTL8822E."""
    words = words.astype(np.int64)
    part = lambda low: ((words << (52 - low)) >> 52).astype(np.float64)
    both = np.stack([part(0) + 1j * part(12), part(44) + 1j * part(32)])
    return both - both.mean(axis=1, keepdims=True)


class Unfolder:
    """Works on one recording."""

    def __init__(self, y, pilots):
        # The last samples of a recording may be damaged. Zeros behind it give a length that suits both rates and the FFT.
        self.last = y.shape[1] - 32
        self.n = -(-y.shape[1] // 1200) * 1200
        self.y = np.zeros((2, self.n), dtype=complex)
        self.y[:, :self.last] = y[:, :self.last]
        self.pilots = pilots
        self.m = round(self.n * UP / FS)
        self.time = np.arange(self.n) / FS
        # The bins of the signal that are in use at 22.4 MS/s, and where each lands at 10 MS/s.
        bins = np.arange(-self.m // 2, self.m // 2)
        self.freq = bins * FS / self.n
        used = np.abs(self.freq) < 9.6e6
        self.bins, self.freq = bins[used], self.freq[used]
        self.low = self.bins % self.n

    def symbols(self, start):
        """Numbers of the symbols that are there but for a part of the prefix, `start` being that of the burst in seconds."""
        begins = start + np.arange(BURST) * SYMBOL / UP
        return np.flatnonzero((begins > -6e-6) & (begins + (SYMBOL - EARLIEST) / UP < self.last / FS))

    def spectrum(self, carriers, which, start):
        """Spectrum of the sent signal, with the bins of self.bins."""
        first = round(start * UP)
        early = start * UP - first
        x = np.zeros(self.m, dtype=complex)
        grid = np.zeros((which.size, FFT), dtype=complex)
        grid[:, CARRIERS % FFT] = carriers * np.exp(-2j * np.pi * CARRIERS * early / FFT)
        body = np.fft.ifft(grid, axis=1) * FFT
        for row, symbol in zip(body, which):
            at = first + symbol * SYMBOL
            x[np.arange(at, at + SYMBOL) % self.m] = np.r_[row[-PREFIX:], row]
        return np.fft.fft(x)[self.bins] / self.m

    def columns(self, spectrum, taps):
        """What the signal gives at 10 MS/s for each delay."""
        folded = np.zeros((taps.size, self.n), dtype=complex)
        for row, tap in zip(folded, taps):
            part = spectrum * np.exp(-2j * np.pi * self.freq * tap)
            row[:] = np.bincount(self.low, part.real, self.n) + 1j * np.bincount(self.low, part.imag, self.n)
        return np.fft.ifft(folded, axis=1) * self.n

    def fit(self, y, spectrum, which, start, taps=TAPS):
        """Delays of the channels of both antennas by least squares, and the shares of the power that they explain."""
        first = (start + which[0] * SYMBOL / UP) * FS + 12
        inside = slice(max(5, int(first)), min(self.last, int((start + (which[-1] + 1) * SYMBOL / UP) * FS) - 5))
        a = self.columns(spectrum, taps)[:, inside]
        gram = a.conj() @ a.T
        gram += np.eye(taps.size) * np.trace(gram).real / taps.size * 1e-3
        right = a.conj() @ y[:, inside].T
        h = np.linalg.solve(gram, right)
        power = (np.abs(y[:, inside]) ** 2).sum(axis=1)
        left = (np.abs(y[:, inside].T - a.T @ h) ** 2).sum(axis=0)
        return h.T, 1 - left / power, left / (inside.stop - inside.start)

    def separate(self, y, h, noise):
        """The signal's own spectrum, from both antennas."""
        at = h @ np.exp(-2j * np.pi * np.outer(TAPS, self.freq))
        spectra = np.fft.fft(y, axis=1) / self.n
        # Of a bin, for a signal of 1 there.
        noise = noise / self.n / (CARRIERS.size / self.freq.size)
        cover = np.zeros((2, 2, self.n), dtype=complex)
        for i in range(2):
            cover[i, i] = noise[i]
            for j in range(2):
                value = at[i] * at[j].conj()
                cover[i, j] += np.bincount(self.low, value.real, self.n) + 1j * np.bincount(self.low, value.imag, self.n)
        inverse = np.linalg.inv(cover.transpose(2, 0, 1))
        filtered = np.einsum("nij,jn->in", inverse, spectra)
        clean = (at.conj() * filtered[:, self.low]).sum(axis=0)
        # How much of the signal comes through; the rest is what MMSE takes away.
        gain = np.einsum("ik,kij,jk->k", at.conj(), inverse[self.low], at).real
        return clean, gain

    def carriers(self, clean, which, start):
        """The points of the symbols."""
        x = np.zeros(self.m, dtype=complex)
        x[self.bins] = clean
        x = np.fft.ifft(x) * self.m
        first = round(start * UP)
        begins = np.minimum(first + which * SYMBOL + PREFIX - EARLY, int(self.last * UP / FS) - FFT)
        late = begins - (start * UP + which * SYMBOL + PREFIX)
        rows = np.stack([x[begin:begin + FFT] for begin in begins])
        return np.fft.fft(rows, axis=1)[:, CARRIERS % FFT] / FFT * np.exp(-2j * np.pi * CARRIERS * late[:, None] / FFT)

    def refine(self, start, offset):
        """search() is right to a few microseconds only. Takes the start where the pilots of some symbols fit best."""
        y = self.y * np.exp(-2j * np.pi * offset * SPACING * self.time)
        best = (0.0, start)
        for shift in np.arange(-8, 8.1, 1.6) * 1e-6:
            which = self.symbols(start + shift)[1:5]
            if which.size < 4:
                continue
            for half in range(2):
                h, share, _ = self.fit(y, self.spectrum(self.pilots[half][which], which, start + shift), which, start + shift, TAPS[::2])
                if share.sum() > best[0]:
                    best = (share.sum(), start + shift + TAPS[::2][np.argmax(np.abs(h).sum(axis=0))])
        return best[1]

    def run(self, start, offset):
        """`start` of the burst in seconds, `offset` in carriers. Returns the signal at 20 MS/s and what was found."""
        best = None
        which = self.symbols(start)
        if which.size < 8:
            return None
        for half in range(2):
            pilots = self.spectrum(self.pilots[half][which], which, start)
            for fine in np.arange(-0.06, 0.061, 0.02):
                y = self.y * np.exp(-2j * np.pi * (offset + fine) * SPACING * self.time)
                h, share, noise = self.fit(y, pilots, which, start, TAPS[::2])
                if best is None or share.sum() > best[0]:
                    best = (share.sum(), half, fine)
        _, half, fine = best
        y = self.y * np.exp(-2j * np.pi * (offset + fine) * SPACING * self.time)
        known = self.pilots[half][which]
        pilots = self.spectrum(known, which, start)
        h, share, noise = self.fit(y, pilots, which, start)
        # Here "noise" is mostly the data, so a guess takes its place.
        noise = np.full(2, np.mean(np.abs(y[:, :self.last]) ** 2) * 0.02)
        bits = 0
        for _ in range(5):
            clean, gain = self.separate(y, h, noise)
            clean = clean / np.maximum(gain, 0.02)
            points = self.carriers(clean, which, start)
            at_pilots = known != 0
            phase = np.array([np.vdot(k[p], v[p]) for k, v, p in zip(known, points, at_pilots)])
            points = points * np.exp(-1j * np.angle(phase))[:, None]
            size = np.sum((points * known).real) / np.sum(at_pilots)
            other = self.pilots[1 - half][which] != 0
            data = ~at_pilots & ~other
            trust = np.broadcast_to(np.interp(CARRIERS * SPACING, self.freq, gain), points.shape)
            sure = data & (trust > 0.6)
            if bits == 0:
                bits = guess_bits(points[sure] / size)
            guess = np.where(data, expect(points / size, bits, 1 / np.clip(trust, 0.02, 0.998) - 1), known)
            guess = guess * np.exp(1j * np.angle(phase))[:, None]
            sent = self.spectrum(guess, which, start)
            h, share, noise = self.fit(y, sent, which, start)
        clean, gain = self.separate(y, h, noise)
        out = np.zeros(2 * self.n, dtype=complex)
        # Scaled for even noise, so that the decoder sees from the strength of a carrier how sure it is.
        gain = np.clip(gain, 0.001, 0.999)
        out[self.bins % (2 * self.n)] = clean / np.sqrt(gain * (1 - gain))
        out = np.fft.ifft(out)[:2 * self.last]
        peaks = [TAPS[np.argmax(np.abs(row))] for row in h]
        return out, {"bits": bits, "noise": -10 * np.log10(np.mean(1 - share)), "gain": float(np.mean(gain)), "delay": antenna_delay(h),
                     "peak": peaks, "offset": offset + fine, "h": h}


def antenna_delay(h):
    """How much later antenna B is than A: the slope of the phase between them, in ns."""
    freq = np.arange(-90, 91) * 100e3
    at = h @ np.exp(-2j * np.pi * np.outer(TAPS, freq))
    ratio = at[1] * at[0].conj()
    delays = np.arange(-600, 601, 2) * 1e-9
    fit = np.abs(np.exp(2j * np.pi * np.outer(delays, freq)) @ ratio)
    return float(delays[np.argmax(fit)] * 1e9)


def expect(points, bits, noise):
    """What was sent most likely: near a point of the constellation that point, with much noise something in between."""
    levels = np.arange(POINTS[bits]) * 2.0 - POINTS[bits] + 1
    levels /= np.sqrt(2 * np.mean(levels ** 2))

    def axis(values):
        exponent = -(values[..., None] - levels) ** 2 / noise[..., None]
        weight = np.exp(exponent - exponent.max(axis=-1, keepdims=True))
        return (weight * levels).sum(axis=-1) / weight.sum(axis=-1)

    return axis(points.real) + 1j * axis(points.imag)


def guess_bits(points):
    """From the fourth moment, which noise hardly changes."""
    power = np.abs(points) ** 2
    fourth = np.abs(np.mean(points ** 4)) / np.mean(power) ** 2
    return min(POINTS, key=lambda b: abs({2: 1.0, 4: 0.68, 6: 0.619}[b] - fourth) if b != 6 else abs(0.60 - fourth))


def search(y, pilots, offset):
    """Start of the burst in a recording at 10 MS/s, by the pilots."""
    step, size = 10, 914
    y = y * np.exp(-2j * np.pi * offset * SPACING * np.arange(y.shape[1]) / FS)
    count = (y.shape[1] - size) // step
    at = np.arange(count)[:, None] * step + np.arange(size)
    # 6400 points: every seventh is a carrier.
    values = np.concatenate([np.fft.fft(y[:, part], 6400, axis=2)[:, :, CARRIERS * 7 % 6400] for part in np.array_split(at, 8)], axis=1)
    fits = np.zeros((count, 2, BURST))
    for half in range(2):
        for symbol in range(BURST):
            where = np.flatnonzero(pilots[half][symbol])
            turned = values[:, :, where] * pilots[half][symbol][where]
            turn = turned[:, :, 1:] * turned[:, :, :-1].conj()
            fits[:, half, symbol] = np.abs(turn.sum(axis=2)).sum(axis=0) / np.abs(turn).sum(axis=(0, 2))
    best = (0.0, 0.0)
    for start in range(-int(5143e-6 * FS), count * step, step):
        begins = (start + (np.arange(BURST) * SYMBOL + PREFIX * 0.6) / UP * FS) / step
        inside = np.flatnonzero((begins >= 0) & (begins < count - 1))
        if inside.size >= 6:
            where = np.round(begins[inside]).astype(int)
            quality = fits[where, :, inside].mean(axis=0).max() * inside.size / (inside.size + 1)
            best = max(best, (quality, start / FS))
    return best


def converters(words):
    """Antenna A at two moments 6.25 ns apart, from the words of record.cpp: 8 bits, the later one in the lower bytes."""
    words = words.astype(np.uint64)
    byte = lambda value: (value & np.uint64(0xff)).astype(np.uint8).astype(np.int8).astype(np.float64)
    late = byte(words) + 1j * byte(words >> np.uint64(8))
    early = byte(words >> np.uint64(16)) + 1j * byte(words >> np.uint64(44))
    both = np.stack([early, late])
    return both - both.mean(axis=1, keepdims=True)


def unfold_converters(y):
    """The signal at 20 MS/s. Of each bin, f and f - 10 MHz or f + 10 MHz turn differently in 6.25 ns: nothing has to be
    learned from the signal."""
    n = y.shape[1]
    spectra = np.fft.fft(y, axis=1)
    low = np.fft.fftfreq(n, 1 / FS)
    other = np.where(low < 0, low + FS, low - FS)
    gap = 6.25e-9
    turn, other_turn = np.exp(2j * np.pi * low * gap), np.exp(2j * np.pi * other * gap)
    second = (spectra[1] - spectra[0] * turn) / (other_turn - turn)
    first = spectra[0] - second
    out = np.zeros(2 * n, dtype=complex)
    out[np.round(low / FS * n).astype(int) % (2 * n)] = first
    out[np.round(other / FS * n).astype(int) % (2 * n)] = second
    return np.fft.ifft(out) * 2


def parse(text):
    """The lines of the decoder."""
    lines = []
    for line in text.splitlines():
        v = [float(x) for x in line.split()]
        lines.append({"synced": v[2] >= 0.5, "offset": v[3], "start": v[4], "words": int(v[10]) if len(v) > 7 else 0, "all": int(v[11]) if len(v) > 7 else 0,
                      "symbols": int(v[8]) if len(v) > 7 else 0, "bits": int(v[9]) if len(v) > 7 else 0, "error": v[12] if len(v) > 7 else 0.0,
                      "complete": len(v) > 7 and v[13] == 1, "number": int(v[14]) if len(v) > 7 else -1})
    return lines


def decode(blocks, words, offset_mhz):
    """Runs the normal decoder over recordings of equal length."""
    with tempfile.TemporaryDirectory() as folder:
        path = os.path.join(folder, "r.u64")
        words.astype(np.uint64).tofile(path)
        return parse(subprocess.run([blocks, "decode", path, str(words.shape[1]), str(offset_mhz)], capture_output=True, text=True, check=True).stdout)


def pack(signal):
    """The format of the RTL8822E, with the same signal at both antennas."""
    signal = signal * 300 / np.sqrt(np.mean(np.abs(signal) ** 2))
    i, q = (np.clip(np.round(v), -2047, 2047).astype(np.int64).astype(np.uint64) & np.uint64(0xfff) for v in (signal.real, signal.imag))
    return i | q << np.uint64(12) | q << np.uint64(32) | i << np.uint64(44)


def work(job):
    """One recording, in a process of its own."""
    words, start, offset, options = job
    y = antennas(words)
    if options.shift_b:
        freq = np.fft.fftfreq(y.shape[1], 1 / (2 * FS))
        # The signal is around 10 MHz here, so the frequencies count from there.
        y[1] = np.fft.ifft(np.fft.fft(y[1]) * np.exp(-2j * np.pi * (freq - 2 * FS * (freq > 0)) * options.shift_b * 1e-9))
    if options.mode == "half":
        y = y[:, options.phase::2]
        start -= options.phase / (2 * FS)
    if start is None:
        quality, start = search(y, PILOTS, offset)
        if quality < options.least:
            return None
        start = Unfolder(y, PILOTS).refine(start, offset)
    result = Unfolder(y, PILOTS).run(start, offset)
    if result is None:
        return None
    signal, found = result
    return pack(signal), found


def report(results):
    """How many blocks were right, for each number of symbols."""
    tried = [r for r in results if r["symbols"] >= 8]
    print(f"{len(results)} recordings, {sum(r['synced'] for r in results)} with the signal, complete blocks {sum(r['complete'] for r in tried)} of {len(tried)} tried")
    if tried:
        print(f"offset of the carrier {np.median([r['offset'] for r in tried]):.3f}, points {np.median([r['error'] for r in tried]):.1f} dB")
    for symbols in range(8, 13):
        those = [r for r in tried if r["symbols"] == symbols]
        if those:
            print(f"  {symbols} symbols: {sum(r['complete'] for r in those)} of {len(those)} blocks")


def main():
    global PILOTS
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("mode", choices=["half", "direct", "raw"])
    parser.add_argument("file")
    parser.add_argument("--blocks", default=os.path.join(HERE, "build", "blocks"), help="the decoder, built from blocks.cpp")
    parser.add_argument("--samples", type=int, default=16384, help="of each recording")
    parser.add_argument("--offset", type=float, help="direct: error of the carrier in units of 10.9 kHz, as `half` prints it")
    parser.add_argument("--phase", type=int, default=0, help="half: which samples to keep")
    parser.add_argument("--shift-b", type=float, default=0, help="computed recordings only: antenna B so many ns later")
    parser.add_argument("--least", type=float, default=0.3, help="direct: least quality of the pilots")
    parser.add_argument("--most", type=int, default=10 ** 9, help="recordings to take")
    options = parser.parse_args()
    PILOTS = tables(options.blocks)
    words = np.fromfile(options.file, dtype=np.uint64)
    words = words[:words.size // options.samples * options.samples].reshape(-1, options.samples)
    if options.mode == "raw":
        words = words[:options.most]
        report(decode(options.blocks, np.stack([pack(unfold_converters(converters(w))) for w in words]), 0))
        return
    if options.mode == "half":
        whole = decode(options.blocks, words, 10)
        use = [n for n, r in enumerate(whole) if r["complete"]][:options.most]
        print(f"20 MS/s: {len(words)} recordings, {sum(r['synced'] for r in whole)} with the signal, {len(use)} with a complete block")
        if not use:
            sys.exit("nothing to compare with")
        offset = float(np.median([whole[n]["offset"] for n in use]))
        print(f"offset of the carrier {offset:.3f}, points {np.median([whole[n]['error'] for n in use]):.1f} dB")
        jobs = [(words[n], whole[n]["start"] / (2 * FS), whole[n]["offset"], options) for n in use]
    else:
        if options.offset is None:
            parser.error("direct needs --offset")
        use = list(range(len(words)))[:options.most]
        jobs = [(words[n], None, options.offset, options) for n in use]
    context = multiprocessing.get_context("fork")
    with context.Pool(os.cpu_count()) as pool:
        results = pool.map(work, jobs, chunksize=1)
    good = [(n, r) for n, r in zip(use, results) if r is not None]
    print(f"10 MS/s: {len(good)} recordings separated")
    if not good:
        return
    after = decode(options.blocks, np.stack([r[0] for _, r in good]), 0)
    complete = 0
    wrong = 0
    for (n, (_, found)), r in zip(good, after):
        complete += r["complete"]
        if options.mode == "half" and r["complete"] and r["number"] != whole[n]["number"]:
            wrong += 1
    tried = [r for r in after if r["symbols"] >= 8]
    print(f"complete blocks {complete} of {len(tried)} tried, {len(use) if options.mode == 'half' else len(good)} recordings; {wrong} with another number than before")
    if tried:
        print(f"right words {sum(r['words'] for r in tried)} of {sum(r['all'] for r in tried)}, points {np.median([r['error'] for r in tried]):.1f} dB")
    for symbols in range(8, 13):
        those = [r for r in tried if r["symbols"] == symbols]
        if those:
            print(f"  {symbols} symbols: {sum(r['complete'] for r in those)} of {len(those)} blocks")
    delays = [found["delay"] for _, (_, found) in good]
    print(f"antenna B later than A by {np.median(delays):.0f} ns (middle half {np.percentile(delays, 25):.0f} to {np.percentile(delays, 75):.0f})")
    print(f"explained signal over the rest {np.median([found['noise'] for _, (_, found) in good]):.1f} dB, kept after the separation {np.median([found['gain'] for _, (_, found) in good]):.2f}")


if __name__ == "__main__":
    main()
