"""Decodes an NTSC recording of analog_stream (5 MS/s, both antennas) into pictures.

usage: decode.py recording.bin output_prefix [first field] [fields]

The chip takes every 16th sample of its receiver without a filter, so each one still is a true phase
of the FM signal. The mean frequency between two samples is only known modulo 5 MHz, less than the
range from black to white. Antenna B is sampled SKEW later in the signal than antenna A, which cuts
every 200 ns into two unequal steps: the short one tells the multiple of 5 MHz, and both together
are dense enough for the 3.58 MHz colour carrier.
"""
import sys
import numpy as np
from PIL import Image

FS = 5.0            # MHz
SKEW_RANGE = np.arange(-0.195, 0.196, 0.001)
LINE = 63.5556      # us
WIDTH = 320


def load(name, seconds):
    w = np.fromfile(name, '<u8', int(seconds * FS * 1e6))
    part = lambda s: (((w >> np.uint64(s)) & np.uint64(0xfff)).astype(np.int32) ^ 0x800) - 0x800
    a = (part(0) + 1j * part(12)).astype(np.complex64)
    b = (part(24) + 1j * part(36)).astype(np.complex64)
    return a - a.mean(), b - b.mean()


def fold(u, period, start, count):
    """Mean of the unit vectors u at 0.2 us steps of the line, over some lines."""
    n = int(LINE * FS)
    index = np.rint((start + np.arange(count)[:, None] * period) * FS + np.arange(n)).astype(int)
    return u[np.clip(index, 0, len(u) - 1)].mean(0)


def find_sync(m):
    """Start of the horizontal sync in a folded line, sync depth in MHz and a quality."""
    r = np.concatenate([m, m, m])
    c = np.concatenate([[0], np.cumsum(r)])
    n = len(m)
    at = np.arange(n) + n
    mean = lambda t0, t1: (c[at + round(t1 * FS)] - c[at + round(t0 * FS)]) / (round(t1 * FS) - round(t0 * FS))
    tip, front, back = mean(0.4, 4.4), mean(-1.2, -0.2), mean(5.0, 9.0)
    depth = np.angle(back * np.conj(tip)) / 2 / np.pi * FS
    quality = abs(tip) + abs(back) * .5 + (front * np.conj(back) / np.maximum(abs(back), 1e-6)).real * .5
    quality = np.where((depth > 0.9) & (depth < 2.4), quality, 0)
    k = int(quality.argmax())
    return k / FS, depth[k], quality[k]


def local_mean(t, v, w, at, half):
    """Hann-weighted mean of irregular samples around the times in `at`."""
    first = np.searchsorted(t, at - half)
    n = int(np.ceil(2 * half * 2 * FS)) + 2
    index = np.clip(first[..., None] + np.arange(n), 0, len(t) - 1)
    u = (t[index] - at[..., None]) / half
    k = np.where(abs(u) < 1, 1 + np.cos(np.pi * u), 0) * w[index]
    return (k * v[index]).sum(-1) / np.maximum(k.sum(-1), 1e-9)


def multiples(f5, p1, p2, short, long_, base, period, count, depth):
    """How many times 5 MHz to add to each sample: the likeliest way along every line.

    One multiple turns the phase of the two steps against each other by an angle that depends on
    the skew, 90 degrees at 175 ns. That is not enough for single samples, so the lines above and
    below and a price for jumps of the brightness help.
    """
    n = len(f5)
    width = int(period * FS) + 1
    first = np.ceil((base + np.arange(count) * period) * FS).astype(int)
    index = np.minimum(first[:, None] + np.arange(width), n - 1)
    f = f5[index]
    turn = (p2 - 2 * np.pi * f5 * short - p1 + 2 * np.pi * f5 * long_)[index]
    states = np.array([-1, 0, 1])
    per_state = 2 * np.pi * FS * (short - long_)
    quiet = np.exp(1j * turn[:, 5:47 - 1])                       # sync and porches, where the multiple is known
    known = np.where(f[:, 5:46] > FS - depth - 1, -1, 0) * per_state
    spread = 1 - abs((quiet * np.exp(-1j * known)).mean())
    sharp = min(1 / max(2 * spread, 1e-3), 20.0)
    print('phase noise %.0f degrees, one multiple is %.0f degrees' % (np.degrees(np.sqrt(1 / sharp)), np.degrees((per_state + np.pi) % (2 * np.pi) - np.pi)))
    cost = sharp * (1 - np.cos(turn[..., None] - per_state * states))
    value = f[..., None] + FS * states
    cost += 20 * ((value < -depth - 1.0) | (value > depth * 2.5 + 1.8))
    total = cost.copy()
    for shift in (-1, 1):                                        # neighbour lines, same frequency
        other, other_f = np.roll(cost, shift, 0), np.roll(f, shift, 0)
        k = np.rint((value - other_f[..., None]) / FS).astype(int)
        total += 0.6 * np.where(abs(k) <= 1, np.take_along_axis(other, np.clip(k + 1, 0, 2), 2), 6.0)
    best = total[:, 0]
    came = np.zeros((count, width, 3), np.int8)
    for x in range(1, width):
        jump = np.minimum(abs(value[:, x, :, None] - value[:, x - 1, None, :]), 6.0) * 1.0
        way = best[:, None, :] + jump
        came[:, x] = way.argmin(2)
        best = total[:, x] + way.min(2)
    state = best.argmin(1)
    out = np.zeros(n)
    for x in range(width - 1, -1, -1):
        out[index[:, x]] = states[state]
        state = came[np.arange(count), x, state]
    return out


def main():
    name, prefix = sys.argv[1:3]
    first_field = int(sys.argv[3]) if len(sys.argv) > 3 else 5
    fields = int(sys.argv[4]) if len(sys.argv) > 4 else 2
    a, b = load(name, (first_field + fields + 12) / 59.94)
    step = a[1:] * np.conj(a[:-1])
    u = step / np.maximum(abs(step), 1)

    # Line timing: one start for every 200 lines, then a straight line through them.
    period = LINE
    for lines, search in ((200, 1), (200, 0)):
        starts = np.arange(0, len(u) / FS - (lines + 2) * period, lines * period)
        found = [find_sync(fold(u, period, s, lines)) for s in starts]
        offset = np.array([f[0] for f in found])
        offset = np.unwrap(offset / period * 2 * np.pi) / 2 / np.pi * period
        slope, base = np.polyfit(np.arange(len(starts)), offset, 1)
        residual = offset - slope * np.arange(len(starts)) - base
        if search:
            period += slope / lines
    depth = float(np.median([f[1] for f in found]))
    print('line %.4f us, sync depth %.2f MHz, quality %.2f, timing scatter %.2f us' % (period, depth, np.median([f[2] for f in found]), residual.std()))
    start = lambda n: base + n * (period + slope / lines)      # start of the sync of line n
    period += slope / lines
    count = int((len(u) / FS - base) / period) - 2

    t5 = np.arange(len(u)) / FS + 0.1
    line_of = lambda t: (t - base) / period
    n_line = np.floor(line_of(t5)).astype(int)
    in_line = t5 - (base + n_line * period)

    # Black level of each line from its back porch, smoothed over the lines around it.
    ok = (n_line >= 0) & (n_line < count)
    def per_line(v, t0, t1, smooth):
        s = ok & (in_line > t0) & (in_line < t1)
        r = np.bincount(n_line[s], v.real[s], count) + 1j * np.bincount(n_line[s], v.imag[s], count)
        return np.convolve(r, np.ones(smooth), 'same')
    porch = per_line(u, 7.9, 9.2, 9) + per_line(u, -1.2 + period, -0.2 + period, 9)
    black = np.angle(porch)
    f5 = np.angle(u * np.exp(-1j * black[np.clip(n_line, 0, count - 1)])) / 2 / np.pi * FS

    # Vertical sync: lines that are at the sync level most of the time.
    low = abs((f5 + depth + FS / 2) % FS - FS / 2) < 0.5
    share = np.bincount(n_line[ok], low[ok], count) / (period * FS)
    kernel = np.convolve(share, np.ones(3), 'same')
    pos = np.arange(count)
    score = [kernel[np.rint(np.arange(p, count - 1, 262.5)).astype(int)].mean() for p in range(min(263, count))]
    v0 = int(np.argmax(score))
    print('vertical sync at line %d, %.0f%% of it at the sync level' % (v0, 100 * max(score) / 3))

    # Skew between the antennas: the one that makes their phase difference follow the video.
    cross = b[:-1] * np.conj(a[:-1])
    cross /= np.maximum(abs(cross), 1)
    s = np.flatnonzero(ok & (f5 > -0.3) & (f5 < 2.4))[:400000]
    blocks = s // 2000
    strength = []
    for skew in SKEW_RANGE:
        r = cross[s] * np.exp(-2j * np.pi * f5[s] * skew)
        strength.append(abs(np.bincount(blocks, r.real) + 1j * np.bincount(blocks, r.imag)).sum() / len(s))
    skew = float(SKEW_RANGE[int(np.argmax(strength))])
    print('antenna B is %.0f ns later in the signal, phase agreement %.2f' % (1000 * skew, max(strength)))
    if skew < 0:
        a, b, skew = b, a, -skew

    # Two steps for every sample, both relative to the black level.
    n = len(u)
    c1 = b[:n] * np.conj(a[:n])
    c2 = a[1:n + 1] * np.conj(b[:n])
    line = np.clip(n_line, 0, count - 1)
    # The phase between the antennas drifts slowly: many lines give it without noise.
    calibration = lambda c: np.angle(per_line(c / np.maximum(abs(c), 1), 7.9, 9.2, 61) + per_line(c / np.maximum(abs(c), 1), period - 1.2, period - 0.2, 61))[line]
    short, long_ = FS ** -1 - skew, skew
    p1 = np.angle(c1 * np.exp(-1j * calibration(c1)))
    p2 = np.angle(c2 * np.exp(-1j * calibration(c2)))
    whole = f5 + FS * multiples(f5, p1, p2, short, long_, base, period, count, depth)
    if skew < 0.015:
        # Both antennas are sampled at once: no steps between, only the mean over 200 ns.
        f1, f2 = whole, whole
        short = long_ = FS ** -1
    else:
        f1 = p1 / 2 / np.pi / long_
        f1 += np.rint((whole - f1) * long_) / long_
        f2 = p2 / 2 / np.pi / short
        f2 += np.rint((whole - f2) * short) / short

    t = np.empty(2 * n); f = np.empty(2 * n); w = np.empty(2 * n)
    base_t = np.arange(n) / FS
    t[::2], t[1::2] = base_t + skew / 2, base_t + skew + short / 2
    f[::2], f[1::2] = f1, f2
    # The error of a phase does not depend on the length of the step, that of a frequency does.
    w[::2], w[1::2] = long_ ** 2, short ** 2
    length = np.empty(2 * n)
    length[::2], length[1::2] = long_, short

    # Colour carrier: 227.5 cycles per line.
    carrier = 227.5 / period
    slow = local_mean(t, f, w, t, 0.30)
    gain = np.sinc(carrier * length)
    colour = (f - slow) * np.exp(-2j * np.pi * carrier * (t - base)) / gain * 2
    colour_weight = w * gain ** 2

    x = np.linspace(9.6, 62.0, WIDTH)
    black_white, coloured = [], []
    for field in range(first_field, first_field + fields):
        top = v0 + field * 262.5
        rows = int(np.floor(top)) + 17 + np.arange(240)
        rows = np.minimum(rows, count - 2)
        at = start(rows)[:, None] + x
        y = local_mean(t, f, w, at, 0.24)
        burst = local_mean(t, colour, colour_weight, start(rows)[:, None] + np.arange(5.8, 7.4, 0.2), 0.4).mean(1)
        c = local_mean(t, colour, colour_weight, at, 0.55)
        reference = burst.mean()
        c = c * np.exp(-1j * np.angle(reference)) * -1
        c[1:-1] = c[1:-1] * .5 + (c[:-2] + c[2:]) * .25        # brightness leaking in changes sign with every line
        white = depth * 2.5
        # The burst is as large as the sync is deep / 2; scale colour by what is left of it.
        c *= (depth / 2) / max(abs(reference), 1e-3)
        y, c = y / white, c / white
        if field == first_field:
            print('burst %.2f MHz (sent: about %.2f), steady to %.0f degrees' % (abs(reference), depth / 2, np.degrees(np.std(np.angle(burst / reference)))))
            print('brightness 1%% / 50%% / 99%%: %.2f %.2f %.2f of white' % tuple(np.percentile(y, [1, 50, 99])))
        i, v = c.real, c.imag
        rgb = np.stack([y + 1.14 * v, y - .395 * i - .581 * v, y + 2.03 * i], -1)
        black_white.append(y)
        coloured.append(rgb)
    top_first = 1 if (v0 + first_field * 262.5) % 1 else 0
    def save(pictures, name):
        out = [Image.fromarray(np.clip(p * 255, 0, 255).astype(np.uint8)).resize((640, 480), Image.BICUBIC) for p in pictures]
        out[0].save(name + '.png')
        if len(out) > 2:
            out[0].save(name + '.gif', save_all=True, append_images=out[1:], duration=17, loop=0)
    save(black_white, prefix + '_bw')
    save(coloured, prefix + '_colour')


main()
