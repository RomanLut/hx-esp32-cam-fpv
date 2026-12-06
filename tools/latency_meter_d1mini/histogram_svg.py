"""Builds a small SVG histogram of glass-to-glass latency from a latency meter serial log.

Usage: python histogram_svg.py <serial_log.txt> <out.svg> "<title>" [--min-ms 25] [--max-ms 110] [--range 30 120] [--max-trial N]

The log is the meter's serial output; every "#<n>  on->bright <ms> ms" line is one trial.
Trials below --min-ms are dropped as false triggers (the screen cannot respond that fast).
All graphs use the same x range so they can be compared side by side in the docs.
"""

import argparse
import re
import statistics

BIN_MS = 5
WIDTH = 360
HEIGHT = 200
PLOT_LEFT = 34
PLOT_RIGHT = 10
PLOT_TOP = 34
PLOT_BOTTOM = 34
BAR_COLOR = "#4a90d9"
MEDIAN_COLOR = "#e0662f"
TEXT_COLOR = "#888888"


#===================================================================================
#===================================================================================
# Reads the on->bright values (ms) from a meter serial log, keeping trial numbers up to
# max_trial (0 = all) so trials printed after the statistics were taken can be excluded.
def read_trials(path, max_trial):
    with open(path, encoding="ascii", errors="replace") as f:
        text = f.read()
    # Only trials after the last statistics reset belong to the measurement.
    text = text.split("Statistics reset.")[-1]
    trials =[(int(n), float(v)) for n, v in re.findall(r"#(\d+)\s+on->bright ([\d.]+) ms", text)]
    return [v for n, v in trials if max_trial == 0 or n <= max_trial]


#===================================================================================
#===================================================================================
# Renders the histogram as an SVG string with a transparent background, so it reads in
# both light and dark GitHub themes.
def render_svg(values, title, range_min, range_max):
    bins = list(range(range_min, range_max, BIN_MS))
    counts = [sum(1 for v in values if lo <= v < lo + BIN_MS) for lo in bins]
    top = max(max(counts), 1)
    plot_w = WIDTH - PLOT_LEFT - PLOT_RIGHT
    plot_h = HEIGHT - PLOT_TOP - PLOT_BOTTOM
    bar_w = plot_w / len(bins)

    def x_of(ms):
        return PLOT_LEFT + (ms - range_min) / (range_max - range_min) * plot_w

    median = statistics.median(values)
    out = []
    out.append(f'<svg xmlns="http://www.w3.org/2000/svg" width="{WIDTH}" height="{HEIGHT}" '
               f'viewBox="0 0 {WIDTH} {HEIGHT}" font-family="sans-serif" font-size="11">')
    out.append(f'<text x="{WIDTH / 2}" y="14" text-anchor="middle" font-size="12" '
               f'font-weight="bold" fill="{TEXT_COLOR}">{title}</text>')
    out.append(f'<text x="{WIDTH / 2}" y="27" text-anchor="middle" fill="{TEXT_COLOR}">'
               f'n={len(values)}, median {median:.1f} ms</text>')
    for i, count in enumerate(counts):
        h = count / top * plot_h
        x = PLOT_LEFT + i * bar_w
        y = PLOT_TOP + plot_h - h
        out.append(f'<rect x="{x + 0.5:.1f}" y="{y:.1f}" width="{bar_w - 1:.1f}" height="{h:.1f}" '
                   f'fill="{BAR_COLOR}"/>')
    mx = x_of(median)
    out.append(f'<line x1="{mx:.1f}" y1="{PLOT_TOP}" x2="{mx:.1f}" y2="{PLOT_TOP + plot_h}" '
               f'stroke="{MEDIAN_COLOR}" stroke-width="1.5" stroke-dasharray="3,2"/>')
    base_y = PLOT_TOP + plot_h
    out.append(f'<line x1="{PLOT_LEFT}" y1="{base_y}" x2="{WIDTH - PLOT_RIGHT}" y2="{base_y}" '
               f'stroke="{TEXT_COLOR}"/>')
    for ms in range(range_min, range_max + 1, 10):
        out.append(f'<text x="{x_of(ms):.1f}" y="{base_y + 13}" text-anchor="middle" '
                   f'fill="{TEXT_COLOR}">{ms}</text>')
    out.append(f'<text x="{WIDTH / 2}" y="{HEIGHT - 4}" text-anchor="middle" fill="{TEXT_COLOR}">ms</text>')
    out.append(f'<text x="{PLOT_LEFT - 4}" y="{PLOT_TOP + 4}" text-anchor="end" fill="{TEXT_COLOR}">{top}</text>')
    out.append(f'<text x="{PLOT_LEFT - 4}" y="{base_y}" text-anchor="end" fill="{TEXT_COLOR}">0</text>')
    out.append("</svg>")
    return "\n".join(out) + "\n"


#===================================================================================
#===================================================================================
# Parses arguments, filters false triggers and writes the SVG file.
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log")
    parser.add_argument("out")
    parser.add_argument("title")
    parser.add_argument("--min-ms", type=float, default=25.0)
    parser.add_argument("--range", type=int, nargs=2, default=[30, 120])
    parser.add_argument("--max-trial", type=int, default=0)
    parser.add_argument("--max-ms", type=float, default=0.0, help="drop trials above this value (0 = keep all)")
    args = parser.parse_args()

    values = [v for v in read_trials(args.log, args.max_trial)
              if v >= args.min_ms and (args.max_ms <= 0 or v <= args.max_ms)]
    if not values:
        raise SystemExit("no trials in log")
    with open(args.out, "w", encoding="utf-8") as f:
        f.write(render_svg(values, args.title, args.range[0], args.range[1]))
    print(f"{args.out}: n={len(values)} median={statistics.median(values):.1f} ms")


if __name__ == "__main__":
    main()
