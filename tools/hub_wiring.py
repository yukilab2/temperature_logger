"""Generate the hub perfboard wiring diagrams (実体配線図) and check them.

The layout is data: parts sit on a 2.54 mm hole grid, and wires join holes. The
script writes docs/hub-wiring.svg (seen from the component side),
docs/hub-wiring-solder.svg (seen from the solder side, mirrored left to right)
and docs/hub-wiring.md (the wiring tables). It checks the layout against
independent tables of expected values, checks part bodies and pin spacings
against the parts' drawings, and computes the resistances a builder measures
before the first power-up. It writes each file to a temporary file and replaces
the old files only after every check has passed, so a failed run changes nothing.

Run: python3 tools/hub_wiring.py
"""

import math
import os
from pathlib import Path


def require(ok, msg):
    """Raise AssertionError unless ok. Unlike assert, this survives python -O.

    Args:
        ok: The condition that must hold.
        msg: What is wrong, in words a builder can act on.
    """
    if not ok:
        raise AssertionError(msg)


# ---- board ---------------------------------------------------------------------
PITCH = 2.54                      # mm
COLS, ROWS = 36, 27               # Akizuki B type, 95 x 72 mm (drawing p518.pdf, AK1H008A)
BOARD_W, BOARD_H = 95.0, 72.0
MOUNTS = [(1, 1), (COLS, 1), (1, ROWS), (COLS, ROWS)]   # phi 3.2 holes, 89 x 66 mm apart
NO_HOLE = set(MOUNTS) | {(m[0] + dc, m[1] + dr) for m in MOUNTS for dc, dr in ((1, 0), (-1, 0), (0, 1), (0, -1))
                         if 1 <= m[0] + dc <= COLS and 1 <= m[1] + dr <= ROWS}   # no hole beside a mount
MOUNT_R = 1.6                     # mm, mounting hole radius
MOUNT_KEEP = 3.0                  # mm, M3 washer or spacer radius: nothing in use inside
MOUNT_EDGE = 3.00                 # mm, mounting hole centre to the left and to the bottom board edge
EDGE_X = MOUNT_EDGE                                   # mm from the left board edge to column 1
EDGE_Y = BOARD_H - MOUNT_EDGE - (ROWS - 1) * PITCH    # mm from the top board edge to row 1
N_CH = 6

# TB401-1-4-E (Akizuki drawing rev E): 4 poles, 2 pins per pole, wire inserted from above.
TB_POLES = 4
TB_W = (TB_POLES + 1) * PITCH     # body width 12.7 mm
TB_LEFT, TB_RIGHT = 0.9, 4.19     # body beyond pin 1 and beyond pin 4, mm
TB_ROWGAP = 5.08                  # front pin row to back pin row, mm
TB_FRONT, TB_DEPTH = 2.8, 12.6    # body ahead of the front row; body depth, mm
TB_BACK = TB_DEPTH - TB_FRONT - TB_ROWGAP     # body behind the back row, 4.72 mm
TB_TOL = 0.02                     # mm; 0.9 + 3 x 2.54 + 4.19 = 12.71 against 12.7 in the drawing

# ---- expected values, typed from the sources, not from the layout below ----------
EXPECT_HOLES = 960                # "960-Ø1.00NT" in the board drawing p518.pdf
# Adafruit TCA9548A breakout (ADA-2717) seen from the top, each pin column top to bottom.
EXPECT_U1_LEFT = "VIN GND SDA SCL RST A0 A1 A2 SD0 SC0 SD1 SC1".split()
EXPECT_U1_RIGHT = "SC7 SD7 SC6 SD6 SC5 SD5 SC4 SD4 SC3 SD3 SC2 SD2".split()
EXPECT_U1_SPAN = 15.24            # mm between the two pin columns (0.6 in, 6 pitches)
EXPECT_C1_PITCH = 2.54            # mm between the C1 leads (ITEMS H07)
# CoreS3 SE M-Bus, pins 1 to 30 (CoreS3 SE schematic).
EXPECT_MBUS = ("GND G10 GND G8 GND EN G37 G5 G35 G9 G36 3V3 G44 G43 G18 G17 G12 G11 G2 G1 "
               "G6 G7 G13 G0 NC G14 NC 5V NC BAT").split()
# J1 wire -> CoreS3 SE M-Bus pin number and that pin's name in the CoreS3 SE pinout.
EXPECT_J1 = {"3V3": (12, "3V3"), "GND": (1, "GND"), "SDA": (19, "G2"),
             "SCL": (20, "G1"), "RST": (8, "G5")}
MBUS_NEVER = (6, "EN")            # the ESP32 reset: no wire may land on it
EXPECT_POLES = ["G", "D", "C", "3"]           # left to right, seen from the component side
EXPECT_OHMS = {f"R{k}{s}": v for k in range(N_CH) for s, v in (("A", 2200), ("B", 2200), ("C", 100))}
R_PART = {2200: ("1/6 W", 1.8), 100: ("1/4 W", 2.5)}   # ohms -> rating, body diameter mm (ITEMS H05, H06)


def expected_netlist():
    """Build the intended connections from the expected-values table alone.

    Returns:
        A set of frozensets. Each frozenset holds the part.pin labels of one net.
    """
    nets = {"3V3": {"U1.VIN", "J1.3V3", "C1.+"}, "GND": {"U1.GND", "J1.GND", "C1.-"},
            "SDA": {"U1.SDA", "J1.SDA"}, "SCL": {"U1.SCL", "J1.SCL"}, "RST": {"U1.RST", "J1.RST"}}
    for k in range(N_CH):
        nets["3V3"].add(f"R{k}C.1")
        nets["GND"].add(f"T{k}.G")
        nets[f"SD{k}"] = {f"U1.SD{k}", f"R{k}A.1", f"T{k}.D"}
        nets[f"SC{k}"] = {f"U1.SC{k}", f"R{k}B.1", f"T{k}.C"}
        nets[f"V{k}"] = {f"R{k}C.2", f"R{k}A.2", f"R{k}B.2", f"T{k}.3"}
    unused = ["A0", "A1", "A2"] + [f"{s}{k}" for k in range(N_CH, 8) for s in ("SD", "SC")]
    for name in unused:
        nets[f"U1.{name}"] = {f"U1.{name}"}
    return {frozenset(v) for v in nets.values()}


# ---- parts -----------------------------------------------------------------------
pins = {}      # hole (col, row) -> (part.pin label, net)
bodies = []    # (part, x0, y0, x1, y1): component-side footprint, grid units


def pin(hole, label, net):
    require(hole not in pins, f"hole {hole} used by {pins.get(hole)} and {label}")
    pins[hole] = (label, net)


U1_LEFT = ["VIN", "GND", "SDA", "SCL", "RST", "A0", "A1", "A2", "SD0", "SC0", "SD1", "SC1"]
U1_RIGHT = ["SC7", "SD7", "SC6", "SD6", "SC5", "SD5", "SC4", "SD4", "SC3", "SD3", "SC2", "SD2"]
U1_LC, U1_RC, U1_R0 = 13, 19, 2   # pin columns, first pin row (two 1x12 sockets)
U1_NET = {"VIN": "3V3", "GND": "GND", "SDA": "SDA", "SCL": "SCL", "RST": "RST"}
for i, name in enumerate(U1_LEFT):
    pin((U1_LC, U1_R0 + i), f"U1.{name}", U1_NET.get(name, name))
for i, name in enumerate(U1_RIGHT):
    pin((U1_RC, U1_R0 + i), f"U1.{name}", name)
bodies.append(("U1", U1_LC - 0.5, U1_R0 - 0.5, U1_RC + 0.5, U1_R0 + 11.5))

# J1: five wires from the M-Bus plug. (net, M-Bus pin, wire colour, colour name)
J1_C = 4
J1 = [("3V3", 12, "#d32f2f", "赤"), ("GND", 1, "#212121", "黒"), ("SDA", 19, "#f9a825", "黄"),
      ("SCL", 20, "#9e9e9e", "白"), ("RST", 8, "#6a1b9a", "紫")]
for i, (net, *_) in enumerate(J1):
    pin((J1_C, 2 + i), f"J1.{net}", net)

# C1: 10 uF ceramic, radial, between the 3V3 row and the GND row. The body box
# follows the pins: C1_W along the line through both leads, C1_T across it.
C1_HOLES = ((6, 2), (6, 3))
C1_W, C1_T = 5.0, 3.5             # mm
pin(C1_HOLES[0], "C1.+", "3V3")
pin(C1_HOLES[1], "C1.-", "GND")
C1_MID = tuple((a + b) / 2 for a, b in zip(*C1_HOLES))
C1_HALF = (C1_W / 2, C1_T / 2) if C1_HOLES[0][1] == C1_HOLES[1][1] else (C1_T / 2, C1_W / 2)
bodies.append(("C1", C1_MID[0] - C1_HALF[0] / PITCH, C1_MID[1] - C1_HALF[1] / PITCH,
               C1_MID[0] + C1_HALF[0] / PITCH, C1_MID[1] + C1_HALF[1] / PITCH))

# Channel block rows, top to bottom.
BUS3V3, VROW, RBOT, TAP = 18, 19, 20, 22
FRONT, GNDBUS, BACK = 24, 25, 26
T_C0, T_STEP = 4, 5               # terminal k: poles G D C 3 at columns col(k) .. col(k)+3


def col(k):
    return T_C0 + T_STEP * k


# Resistors stand: the body sits on one hole, and the bare lead bends over the body
# into the other hole. Every bent lead goes into a Vk hole, so neighbouring bent
# leads are on the same net.
resistors = []   # (name, ohms, hole .1, hole .2, body hole)


def resistor(name, ohms, h1, net1, h2, net2, body):
    pin(h1, f"{name}.1", net1)
    pin(h2, f"{name}.2", net2)
    resistors.append((name, ohms, h1, h2, body))
    xs, ys = (h1[0], h2[0]), (h1[1], h2[1])
    bodies.append((name, min(xs) - 0.5, min(ys) - 0.5, max(xs) + 0.5, max(ys) + 0.5))


POLES = "G D C 3".split()         # left to right; checked against EXPECT_POLES
POLE_NET = {"G": "GND", "D": "SD{k}", "C": "SC{k}", "3": "V{k}"}
terminals = []   # (name, first pole column)
for k in range(N_CH):
    c = col(k)
    for j, p in enumerate(POLES):
        net = POLE_NET[p].format(k=k)
        pin((c + j, FRONT), f"T{k}.{p}", net)
        pin((c + j, BACK), f"T{k}.{p}'", net)
    terminals.append((f"T{k}", c))
    bodies.append((f"T{k}", c - TB_LEFT / PITCH, FRONT - TB_FRONT / PITCH,
                   c + TB_POLES - 1 + TB_RIGHT / PITCH, BACK + TB_BACK / PITCH))
    # RkC 100 ohm: 3V3 bus -> Vk. RkA, RkB 2.2 kohm: SDk, SCk -> Vk (after RkC).
    resistor(f"R{k}C", 100, (c + 3, BUS3V3), "3V3", (c + 3, VROW), f"V{k}", (c + 3, BUS3V3))
    resistor(f"R{k}A", 2200, (c + 1, RBOT), f"SD{k}", (c + 1, VROW), f"V{k}", (c + 1, RBOT))
    resistor(f"R{k}B", 2200, (c + 2, RBOT), f"SC{k}", (c + 2, VROW), f"V{k}", (c + 2, RBOT))

# ---- wires -----------------------------------------------------------------------
# Bare tinned wire on the solder side, as corner points; every segment is straight.
bare = []
W3V3_START = (J1_C - 1, 2)
bare.append([W3V3_START, (U1_LC, 2)])                               # 3V3: J1, C1+, U1.VIN
bare.append([(U1_LC, 3), (2, 3), (2, GNDBUS), (col(N_CH - 1), GNDBUS)])  # GND, down column 2
for i, (net, *_) in enumerate(J1[2:], start=4):
    bare.append([(J1_C, i), (U1_LC, i)])                            # SDA, SCL, RST
bare.append([(J1_C - 1, BUS3V3), (col(N_CH - 1) + 3, BUS3V3)])      # 3V3 bus for RkC
# Channel wires start beside U1, never in a U1 pin hole: one-pitch bridge to the pin.
starts = {}
for k in range(N_CH):
    for sig in ("SD", "SC"):
        name = f"{sig}{k}"
        if name in U1_LEFT:
            r = U1_R0 + U1_LEFT.index(name)
            starts[name] = (U1_LC - 1, r)
            bare.append([(U1_LC - 1, r), (U1_LC, r)])
        else:
            r = U1_R0 + U1_RIGHT.index(name)
            starts[name] = (U1_RC + 1, r)
            bare.append([(U1_RC, r), (U1_RC + 1, r)])
for k in range(N_CH):
    c = col(k)
    bare.append([(c, FRONT), (c, GNDBUS)])                          # G pole -> GND bus
    bare.append([(c + 1, RBOT), (c + 1, FRONT)])                    # SDk: RkA -> D pole
    bare.append([(c + 2, RBOT), (c + 2, FRONT)])                    # SCk: RkB -> C pole
    bare.append([(c + 1, VROW), (c + 3, VROW), (c + 3, FRONT)])     # Vk: RkA, RkB, RkC -> 3 pole

# Insulated wire on the component side: (name, net, colour, points in grid units).
C_SD, C_SC, C_3V3 = "#1565c0", "#2e7d32", "#d32f2f"
insulated = [("W3V3", "3V3", C_3V3, [W3V3_START, (J1_C - 1, BUS3V3)])]
LANE0 = 14       # first free row below U1, for wires that must turn back under it


def simplify(pts):
    """Drop repeated points and points in the middle of a straight run.

    Args:
        pts: Corner points of a polyline.

    Returns:
        The same polyline with only its real corners.
    """
    out = []
    for p in pts:
        if out and p == out[-1]:
            continue
        if len(out) >= 2 and (out[-2][0] == out[-1][0] == p[0] or out[-2][1] == out[-1][1] == p[1]):
            out[-1] = p
            continue
        out.append(p)
    return out


# Each channel wire runs down a free column beside its resistors (gutter) and steps
# sideways onto its tap hole: SDk from column col(k), SCk from column col(k)+4.
# A wire whose gutter lies past its start column leaves along its own row (a
# staircase). A wire that must turn back below U1 takes its own lane column and row.
back_left, back_right = [], []
wires = []
for k in range(N_CH):
    c = col(k)
    for sig, gutter, tap in (("SD", c, (c + 1, TAP)), ("SC", c + 4, (c + 2, TAP))):
        name = f"{sig}{k}"
        sc, sr = starts[name]
        outward = gutter < sc if sc < U1_LC else gutter > sc
        if outward:
            pts = [(sc, sr), (gutter, sr), (gutter, TAP), tap]
        else:
            pts = None
            (back_left if sc < U1_LC else back_right).append((name, gutter, tap))
        wires.append((name, sig, pts))
lanes = {}
for group, step in ((back_left, -1), (back_right, +1)):
    for i, (name, gutter, tap) in enumerate(sorted(group, key=lambda w: -starts[w[0]][1])):
        sc, sr = starts[name]
        lanes[name] = [(sc, sr), (sc + step * i, sr), (sc + step * i, LANE0 + i),
                       (gutter, LANE0 + i), (gutter, TAP), tap]
for name, sig, pts in wires:
    insulated.append((f"W{name}", name, C_SD if sig == "SD" else C_SC, simplify(pts or lanes[name])))

# ---- connectivity ----------------------------------------------------------------


def holes_on(corners):
    """List every hole a straight-segment polyline touches, in order.

    Args:
        corners: Corner points; each segment must be horizontal or vertical.

    Returns:
        The holes along the polyline, corners included, without repeats.
    """
    out = [corners[0]]
    for (c0, r0), (c1, r1) in zip(corners, corners[1:]):
        require((c0 == c1) != (r0 == r1), f"segment {(c0, r0)}-{(c1, r1)} is not straight")
        n = abs(c1 - c0) + abs(r1 - r0)
        dc, dr = (c1 - c0) // n, (r1 - r0) // n
        out += [(c0 + dc * i, r0 + dr * i) for i in range(1, n + 1)]
    return out


def union_find(skip=None):
    """Join holes through bare wire, insulated wire and terminal poles.

    Args:
        skip: The name of one insulated wire to leave out, or None.

    Returns:
        A find function that maps a hole to its group's root hole.
    """
    parent = {}

    def find(a):
        parent.setdefault(a, a)
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    def join(a, b):
        parent[find(a)] = find(b)

    for run in bare:
        hs = holes_on(run)
        for a, b in zip(hs, hs[1:]):
            join(a, b)
    for name, _, _, pts in insulated:
        if name != skip:
            join(pts[0], pts[-1])
    for _, c in terminals:                     # the two pins of a pole are one contact
        for j in range(TB_POLES):
            join((c + j, FRONT), (c + j, BACK))
    return find


find = union_find()
groups = {}
for h, (label, net) in pins.items():
    groups.setdefault(find(h), []).append((label, net))

# ---- checks ----------------------------------------------------------------------
checked = []


def mm_dist(a, b):
    return ((a[0] - b[0]) ** 2 + (a[1] - b[1]) ** 2) ** 0.5 * PITCH


def floor_to(x, digits=1):
    """Round down, so a printed clearance is never larger than the real one.

    Args:
        x: The value.
        digits: Decimals to keep.

    Returns:
        x rounded toward minus infinity at the given decimals.
    """
    f = 10 ** digits
    return math.floor(x * f + 1e-9) / f


# Board: the grid less the mounting holes and their neighbours has the drawing's
# hole count; the mounting holes sit on the corner grid points; every used hole exists.
require(COLS * ROWS - len(NO_HOLE) == EXPECT_HOLES,
        f"a {COLS} x {ROWS} grid less {len(NO_HOLE)} points has {COLS * ROWS - len(NO_HOLE)} holes, "
        f"the drawing has {EXPECT_HOLES}")
require(abs((COLS - 1) * PITCH - 89) < 0.2 and abs((ROWS - 1) * PITCH - 66) < 0.2,
        "the corner grid points are not 89 x 66 mm apart")
used = set(pins) | {h for run in bare for h in holes_on(run)}
used |= {p for _, _, _, pts in insulated for p in pts}
for h in used:
    require(1 <= h[0] <= COLS and 1 <= h[1] <= ROWS, f"hole {h} is off the {COLS} x {ROWS} board")
    require(h not in NO_HOLE, f"hole {h} does not exist: it is a mounting hole or next to one")
    for m in MOUNTS:
        require(mm_dist(h, m) > MOUNT_KEEP, f"hole {h} is within {MOUNT_KEEP} mm of mounting hole {m}")
checked.append(f"穴は {COLS}×{ROWS} の格子から取付穴 {len(MOUNTS)} 点とその上下左右 "
               f"{len(NO_HOLE) - len(MOUNTS)} 点を除いた {EXPECT_HOLES} 個"
               f"（図面どおり）。穴のない点と、取付穴の周り {MOUNT_KEEP:g} mm の穴は使わない")

# Pin spacing of the real parts.
require(abs((BACK - FRONT) * PITCH - TB_ROWGAP) < 0.01 and FRONT < GNDBUS < BACK,
        f"terminal pin rows {FRONT} and {BACK} are {(BACK - FRONT) * PITCH:.2f} mm apart with the GND bus "
        f"on row {GNDBUS}; the part needs {TB_ROWGAP} mm with the bus between them")
require(abs((U1_RC - U1_LC) * PITCH - EXPECT_U1_SPAN) < 0.01,
        f"U1 pin columns are {(U1_RC - U1_LC) * PITCH:.2f} mm apart, the breakout has {EXPECT_U1_SPAN} mm")
require(len({C1_HOLES[0][0], C1_HOLES[1][0]}) + len({C1_HOLES[0][1], C1_HOLES[1][1]}) == 3
        and abs(mm_dist(*C1_HOLES) - EXPECT_C1_PITCH) < 0.01,
        f"C1 leads {C1_HOLES} are {mm_dist(*C1_HOLES):.2f} mm apart, the part has {EXPECT_C1_PITCH} mm in a line")
checked.append(f"足の間隔が部品どおり（端子台の前後のピン {TB_ROWGAP} mm で間に GND の裸線、U1 の 2 列 "
               f"{EXPECT_U1_SPAN} mm、C1 {EXPECT_C1_PITCH} mm）。C1 の本体はピンの位置から描く")

# The layout matches the independent pinout, J1 mapping, M-Bus names, pole order and resistor values.
for i, name in enumerate(EXPECT_U1_LEFT):
    require(pins[(U1_LC, U1_R0 + i)][0] == f"U1.{name}", f"U1 left pin {i + 1} is not {name}")
for i, name in enumerate(EXPECT_U1_RIGHT):
    require(pins[(U1_RC, U1_R0 + i)][0] == f"U1.{name}", f"U1 right pin {i + 1} is not {name}")
MBUS = ["GND", "G10", "GND", "G8", "GND", "EN", "G37", "G5", "G35", "G9", "G36", "3V3",
        "G44", "G43", "G18", "G17", "G12", "G11", "G2", "G1", "G6", "G7", "G13", "G0",
        "NC", "G14", "NC", "5V", "NC", "BAT"]
require(MBUS == EXPECT_MBUS, "M-Bus names differ from the expected table at pins "
        f"{[n + 1 for n in range(max(len(MBUS), len(EXPECT_MBUS))) if MBUS[n:n + 1] != EXPECT_MBUS[n:n + 1]]}")
require({net: mb for net, mb, *_ in J1} == {net: mb for net, (mb, _) in EXPECT_J1.items()},
        "J1 to M-Bus pin numbers differ from the expected table")
for net, (mb, mname) in EXPECT_J1.items():
    require(MBUS[mb - 1] == mname, f"M-Bus pin {mb} is drawn as {MBUS[mb - 1]}, expected {mname}")
require(MBUS[MBUS_NEVER[0] - 1] == MBUS_NEVER[1], "M-Bus pin 6 is not EN in the drawing")
require(all(mb != MBUS_NEVER[0] for _, mb, *_ in J1), "a J1 wire lands on M-Bus pin 6 (EN)")
for name, c in terminals:
    for j, p in enumerate(EXPECT_POLES):
        require(pins[(c + j, FRONT)][0] == f"{name}.{p}", f"{name} pole {j + 1} is not {p}")
require({n: o for n, o, *_ in resistors} == EXPECT_OHMS, "resistor values differ from the expected table")
checked.append("U1 のピン配置・J1 の M-Bus 番号・M-Bus 30 本の名前・極の並び・抵抗値が期待表と一致")

# Connectivity: no shorts, no split nets, and the netlist equals the expected one.
for g, members in groups.items():
    nets = {net for _, net in members}
    require(len(nets) == 1, f"short between nets {sorted(nets)}")
by_net = {}
for h, (_, net) in pins.items():
    by_net.setdefault(net, set()).add(find(h))
for net, gs in by_net.items():
    require(len(gs) == 1, f"net {net} is split into {len(gs)} groups")
made = {frozenset(label for label, _ in members if not label.endswith("'")) for members in groups.values()}
want = expected_netlist()
require(made == want, f"netlist differs. missing {sorted(map(sorted, want - made))}, "
                      f"extra {sorted(map(sorted, made - want))}")
checked.append("ネットが期待表と一致（ショート・分断なし）")

# Bare wire: each connected piece (runs that share a hole) reaches a part pin and
# touches one net, insulated wire ends included; every run end joins something.
wire_ends = {p: name for name, _, _, pts in insulated for p in (pts[0], pts[-1])}
end_net = {p: net for _, net, _, pts in insulated for p in (pts[0], pts[-1])}
bare_holes = {}
for i, run in enumerate(bare):
    for h in holes_on(run):
        bare_holes.setdefault(h, set()).add(i)
seen = set()
for i in range(len(bare)):
    if i in seen:
        continue
    piece, todo = set(), [i]
    seen.add(i)
    while todo:
        for h in holes_on(bare[todo.pop()]):
            piece.add(h)
            for j in bare_holes[h] - seen:
                seen.add(j)
                todo.append(j)
    nets = {pins[h][1] for h in piece if h in pins}
    require(nets, f"the bare wire through {min(piece)} reaches no part pin")
    nets |= {end_net[h] for h in piece if h in end_net}
    require(len(nets) == 1, f"the bare wire through {min(piece)} touches nets {sorted(nets)}")
for i, run in enumerate(bare):
    for end in (run[0], run[-1]):
        require(end in pins or end in wire_ends or len(bare_holes[end]) > 1,
                f"bare run {run[0]}..{run[-1]} ends in {end}, which joins nothing")
checked.append("裸線はつながった塊ごとに部品の足に届き、1 ネットだけに触れる（閉じた輪も検出）。端はすべて何かにつながる")

# Insulated wire: ends sit in free holes and both ends reach a part pin without this wire.
for name, net, _, pts in insulated:
    for end in (pts[0], pts[-1]):
        require(end not in pins, f"{name} ends in {end}, a hole taken by {pins.get(end, ('',))[0]}")
    alone = union_find(skip=name)
    for end in (pts[0], pts[-1]):
        reach = [n for h, (_, n) in pins.items() if alone(h) == alone(end)]
        require(reach, f"{name} end {end} joins no part pin except through {name}")
        require(set(reach) == {net}, f"{name} end {end} joins {set(reach)}, not {net}")
    require(alone(pts[0]) != alone(pts[-1]), f"{name} is redundant: its ends {pts[0]} and {pts[-1]} join without it")
    for h in holes_on(pts)[1:-1]:
        require(h not in pins, f"{name} runs over the pin {pins.get(h, ('',))[0]} at {h}")
require(len(wire_ends) == 2 * len(insulated), "two insulated wires share an end hole")
checked.append("被覆線の端はピン穴の外で、両端とも部品につながる（孤立線なし）。どの線も、外すとネットが切れる（余分な線なし）")


def boxes_meet(a, b):
    """Tell whether two closed boxes (x0, y0, x1, y1) share any point.

    Args:
        a: First box.
        b: Second box.

    Returns:
        True when the boxes touch or overlap.
    """
    return a[0] <= b[2] and b[0] <= a[2] and a[1] <= b[3] and b[1] <= a[3]


def seg_box(p, q):
    return (min(p[0], q[0]), min(p[1], q[1]), max(p[0], q[0]), max(p[1], q[1]))


# Insulated wires never cross, overlap or touch each other (W3V3 included); an
# axis-aligned segment meets another exactly when their bounding boxes meet.
segs = [(name, seg_box(p, q)) for name, _, _, pts in insulated for p, q in zip(pts, pts[1:])]
for i, (na, sa) in enumerate(segs):
    for nb, sb in segs[i + 1:]:
        require(na == nb or not boxes_meet(sa, sb), f"{na} meets {nb}")
checked.append("被覆線どうしの交差・重なり・接触なし")
# Insulated wires stay out of every part body (resistors, terminals, U1, C1).
for name, box in segs:
    for part, *b in bodies:
        require(not boxes_meet(box, b), f"{name} passes through the body of {part}")
checked.append("被覆線は部品の本体（抵抗・端子台・U1・C1）を通らない")
# Part bodies cover only their own pins.
for part, *b in bodies:
    for h, (label, _) in pins.items():
        if not label.startswith(part + "."):
            require(not (b[0] < h[0] < b[2] and b[1] < h[1] < b[3]), f"{part} body covers {label} at {h}")
# Terminal bodies: no overlap, clear of the mounting holes, inside the board outline.
tb = [(p, *b) for p, *b in bodies if p.startswith("T")]
gaps = []
for (pa, *a), (pb, *b) in zip(tb, tb[1:]):
    gaps.append((b[0] - a[2]) * PITCH)
    require(gaps[-1] > -TB_TOL, f"{pa} and {pb} bodies overlap by {-gaps[-1]:.2f} mm")
for i, (pa, *a) in enumerate(tb):
    for pb, *b in tb[i + 2:]:
        require(not boxes_meet(a, b), f"{pa} and {pb} bodies overlap")
mount_clear = []
for p, x0, y0, x1, y1 in tb:
    for m in MOUNTS:
        dx = max(x0 - m[0], 0, m[0] - x1)
        dy = max(y0 - m[1], 0, m[1] - y1)
        mount_clear.append(((dx * dx + dy * dy) ** 0.5) * PITCH)
        require(mount_clear[-1] > MOUNT_KEEP, f"{p} body is {mount_clear[-1]:.1f} mm from mounting hole {m}")
board_edge = (1 - EDGE_X / PITCH, 1 - EDGE_Y / PITCH,
              1 + (BOARD_W - EDGE_X) / PITCH, 1 + (BOARD_H - EDGE_Y) / PITCH)
overhang = max((y1 - board_edge[3]) * PITCH for _, _, _, _, y1 in tb)
require(overhang <= 0, f"terminal bodies stick out {overhang:.2f} mm past the board edge")
checked.append(f"端子台の本体は重ならない（隣とのすき間 {min(gaps):+.2f} mm、図面の丸め）、"
               f"取付穴から {floor_to(min(mount_clear)):.1f} mm 以上、基板の外に出ない")


def seg_gap(a0, a1, b0, b1):
    """Measure the smallest distance between two segments, sampled every 1/20 of each.

    Args:
        a0: One end of the first segment, grid units.
        a1: The other end of the first segment.
        b0: One end of the second segment.
        b1: The other end of the second segment.

    Returns:
        The distance in grid units.
    """
    pa = [(a0[0] + (a1[0] - a0[0]) * t / 20, a0[1] + (a1[1] - a0[1]) * t / 20) for t in range(21)]
    pb = [(b0[0] + (b1[0] - b0[0]) * t / 20, b0[1] + (b1[1] - b0[1]) * t / 20) for t in range(21)]
    return min(mm_dist(p, q) for p in pa for q in pb) / PITCH


# Standing resistors: bodies of different resistors do not touch, and the bare bent
# lead (body hole to lead hole, seen from above) has no bent lead of another net
# within 1.5 pitches, which covers the holes beside it and on the diagonal.
rgaps = []
for i, (na, oa, _, _, ba) in enumerate(resistors):
    for nb, ob, _, _, bb in resistors[i + 1:]:
        rgaps.append(mm_dist(ba, bb) - (R_PART[oa][1] + R_PART[ob][1]) / 2)
        require(rgaps[-1] > 0, f"the bodies of {na} and {nb} touch or overlap by {-rgaps[-1]:.2f} mm")
bent = []        # (resistor, body hole, lead hole, net of the bent lead)
for name, _, h1, h2, body_h in resistors:
    require(body_h in (h1, h2), f"{name} stands on {body_h}, which is not one of its holes")
    lead_h = h2 if body_h == h1 else h1
    bent.append((name, body_h, lead_h, pins[lead_h][1]))
lead_gaps = []
for i, (na, ba, la, neta) in enumerate(bent):
    for nb, bb, lb, netb in bent[i + 1:]:
        if neta != netb:
            lead_gaps.append(seg_gap(ba, la, bb, lb))
            require(lead_gaps[-1] > 1.5, f"the bent leads of {na} ({neta}) and {nb} ({netb}) are "
                                         f"{lead_gaps[-1] * PITCH:.2f} mm apart")
checked.append(f"立てた抵抗の本体どうしは触れない（すき間 {floor_to(min(rgaps)):.1f} mm 以上）。"
               f"曲げたリードは隣・斜め隣と同じネット（違うネットとは {floor_to(min(lead_gaps) * PITCH):.1f} mm 以上）")

# ---- pre-power resistance check ----------------------------------------------------


def solve(a, b):
    """Solve the linear system a x = b by Gauss-Jordan elimination.

    Args:
        a: Square matrix as a list of rows.
        b: Right-hand side.

    Returns:
        The solution x as a list.
    """
    n = len(a)
    m = [row[:] + [b[i]] for i, row in enumerate(a)]
    for k in range(n):
        piv = max(range(k, n), key=lambda i: abs(m[i][k]))
        m[k], m[piv] = m[piv], m[k]
        for i in range(n):
            if i != k and m[i][k]:
                f = m[i][k] / m[k][k]
                for j in range(k, n + 1):
                    m[i][j] -= f * m[k][j]
    return [m[i][n] / m[i][i] for i in range(n)]


def ohms(a, b, with_c1=False):
    """Compute the resistance a meter reads between two holes with U1 out and J1 unplugged.

    Args:
        a: First probe hole.
        b: Second probe hole.
        with_c1: Count C1 as a conductor. Use it only to ask whether a path runs through C1.

    Returns:
        Ohms, 0.0 for the same net, or None when no resistor path joins the holes.
    """
    ga, gb = find(a), find(b)
    if ga == gb:
        return 0.0
    edges = [(find(h1), find(h2), 1.0 / r) for _, r, h1, h2, _ in resistors]
    if with_c1:
        edges.append((find(C1_HOLES[0]), find(C1_HOLES[1]), 1.0))
    adj = {}
    for u, v, _ in edges:
        adj.setdefault(u, set()).add(v)
        adj.setdefault(v, set()).add(u)
    seen, todo = {ga}, [ga]
    while todo:
        for v in adj.get(todo.pop(), ()):
            if v not in seen:
                seen.add(v)
                todo.append(v)
    if gb not in seen:
        return None
    idx = {n: i for i, n in enumerate(n for n in seen if n != gb)}
    g = [[0.0] * len(idx) for _ in idx]
    for u, v, y in edges:
        if u in seen:
            for p, q in ((u, v), (v, u)):
                if p in idx:
                    g[idx[p]][idx[p]] += y
                    if q in idx:
                        g[idx[p]][idx[q]] -= y
    i = [0.0] * len(idx)
    i[idx[ga]] = 1.0
    return solve(g, i)[idx[ga]]


REF = {"3V3": (J1_C, 2), "GND": (J1_C, 3)}     # probe the J1 holes for the 3V3 and GND nets
PROBES = [("D", "3"), ("C", "3"), ("3", "3V3"), ("D", "G"), ("C", "G"), ("3", "G"), ("G", "GND")]
EXPECT_READ = {("D", "3"): 2200, ("C", "3"): 2200, ("3", "3V3"): 100, ("D", "G"): None,
               ("C", "G"): None, ("3", "G"): None, ("G", "GND"): 0}


hole_of = {label: h for h, (label, _) in pins.items()}


def probe_hole(tname, name):
    return REF[name] if name in REF else hole_of[f"{tname}.{name}"]


readings = []    # (terminal, [(value, through C1)])
for tname, c in terminals:
    row = []
    for pa, pb in PROBES:
        a, b = probe_hole(tname, pa), probe_hole(tname, pb)
        v = ohms(a, b)
        want_v = EXPECT_READ[(pa, pb)]
        require((v is None) == (want_v is None) and (v is None or abs(v - want_v) < 0.5),
                f"{tname} {pa}-{pb} reads {v}, expected {want_v}")
        row.append((v, v is None and ohms(a, b, with_c1=True) is not None))
    readings.append((tname, row))
j1_pairs = []
for i, (na, *_) in enumerate(J1):
    for nb, *_ in J1[i + 1:]:
        a, b = (J1_C, 2 + [n for n, *_ in J1].index(na)), (J1_C, 2 + [n for n, *_ in J1].index(nb))
        v = ohms(a, b)
        require(v is None, f"J1 {na}-{nb} reads {v} ohm with U1 out, expected open")
        j1_pairs.append((na, nb, ohms(a, b, with_c1=True) is not None))
checked.append("通電前の抵抗値が期待どおり（D-3・C-3 2.2 kΩ、3-3V3 100 Ω、G 以外と G は開放）")

# U1 socket with U1 out: what a meter reads between neighbouring socket pins.
socket = []      # per column: [(pin a, pin b, ohms or None, through C1)]
for pc, names in ((U1_LC, U1_LEFT), (U1_RC, U1_RIGHT)):
    rows = []
    for i in range(len(names) - 1):
        a, b = (pc, U1_R0 + i), (pc, U1_R0 + i + 1)
        v = ohms(a, b)
        rows.append((names[i], names[i + 1], v, v is None and ohms(a, b, with_c1=True) is not None))
    socket.append(rows)


def mbus_xy(n):
    return (n - 1) % 2, (n - 1) // 2   # (side, position) on the 2 x 15 header


# M-Bus header: the pins beside, facing or diagonal to each used pin, which must read open.
header = []      # (M-Bus pin, J1 net, colour name, [neighbour pins])
used_mb = {mb for _, mb, *_ in J1}
for net, mb, _, cname in sorted(J1, key=lambda w: w[1]):
    x, y = mbus_xy(mb)
    near = [n for n in range(1, 31) if n not in used_mb
            and max(abs(mbus_xy(n)[0] - x), abs(mbus_xy(n)[1] - y)) == 1]
    header.append((mb, net, cname, sorted(near, key=lambda n: (mbus_xy(n)[1] != y and mbus_xy(n)[0] != x, n))))

# ---- drawing ---------------------------------------------------------------------
PX = 10.0                       # px per mm
P = PITCH * PX                  # px per hole pitch
FONT = "Hiragino Sans, Noto Sans CJK JP, sans-serif"
C_BARE, C_BRIDGE = "#757575", "#ef6c00"
HALO = ' stroke="#fff" stroke-width="3" paint-order="stroke"'
R_FILL = {100: "#f8bbd0", 2200: "#fff59d"}


def text_width(s, size):
    """Estimate the drawn width of a string.

    Args:
        s: The text.
        size: Font size in px.

    Returns:
        Width in px: full-width characters count 1 em, others 0.62 em.
    """
    return sum(size * (1.0 if ord(ch) >= 0x2190 else 0.62) for ch in s)


def esc(s):
    return s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


class Canvas:
    """An SVG page that maps holes to pixels and records where each text lands.

    Args:
        width: Page width, px.
        height: Page height, px.
        bx: Pixel x of the board's left edge.
        by: Pixel y of the board's top edge.
        mirror: True draws the board seen from the solder side (column 36 on the left).
    """

    def __init__(self, width, height, bx, by, mirror):
        self.w, self.h, self.bx, self.by, self.mirror = width, height, bx, by, mirror
        self.ox, self.oy = bx + EDGE_X * PX, by + EDGE_Y * PX
        self.out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" '
                    f'viewBox="0 0 {width} {height}" font-family="{FONT}" font-size="11">',
                    f'<rect width="{width}" height="{height}" fill="#fff"/>']
        self.texts = []

    def x(self, c):
        return self.ox + ((COLS - c) if self.mirror else (c - 1)) * P

    def y(self, r):
        return self.oy + (r - 1) * P

    def pts(self, holes):
        return " ".join(f"{self.x(c):.1f},{self.y(r):.1f}" for c, r in holes)

    def box(self, x0, y0, x1, y1, attrs):
        xa, xb = sorted((self.x(x0), self.x(x1)))
        self.add(f'<rect x="{xa:.1f}" y="{self.y(y0):.1f}" width="{xb - xa:.1f}" '
                 f'height="{self.y(y1) - self.y(y0):.1f}" {attrs}/>')

    def add(self, s):
        self.out.append(s)

    def text(self, x, y, s, size=11, anchor="start", attrs=""):
        w = text_width(s, size)
        x0 = {"start": x, "middle": x - w / 2, "end": x - w}[anchor]
        self.texts.append((x0, y - 0.85 * size, x0 + w, y + 0.2 * size, s))
        self.add(f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" text-anchor="{anchor}"{attrs}>'
                 f'{esc(s)}</text>')

    def finish(self, path):
        for x0, y0, x1, y1, s in self.texts:
            require(0 <= x0 and x1 <= self.w and 0 <= y0 and y1 <= self.h, f"text {s!r} is off the page {path.name}")
        for i, a in enumerate(self.texts):
            for b in self.texts[i + 1:]:
                require(not (a[0] < b[2] and b[0] < a[2] and a[1] < b[3] and b[1] < a[3]),
                        f"texts {a[4]!r} and {b[4]!r} overlap in {path.name}")
        return path, "\n".join(self.out + ["</svg>"]) + "\n"


def label_spot(name, pts):
    """Pick where a wire's name goes in the component-side drawing.

    Args:
        name: Wire name.
        pts: The wire's corner points.

    Returns:
        (col, row, anchor, dx, dy): a grid point, a text anchor and a pixel offset.
    """
    if name == "W3V3":
        return pts[0][0], 8.4, "start", 4, 0
    flat = [(abs(q[0] - p[0]), p, q) for p, q in zip(pts[:-2], pts[1:-1]) if p[1] == q[1]]
    flat = [f for f in flat if f[0] >= 2]
    if flat:
        _, p, q = max(flat)
        return (p[0] + q[0]) / 2, p[1], "middle", 0, -4
    p, q = max(zip(pts, pts[1:]), key=lambda s: abs(s[1][1] - s[0][1]))
    return p[0], min(p[1], q[1]) + 2.6, "end", -4, 0


def draw(mirror):
    """Draw one side of the board.

    Args:
        mirror: False for the component side, True for the solder side (mirrored).

    Returns:
        (path, svg text). Nothing is written, so a failed check leaves the old files.
    """
    solder = mirror
    cv = Canvas(1700, 990, 180, 128, False) if not solder else Canvas(1680, 900, 60, 128, True)
    bw, bh = BOARD_W * PX, BOARD_H * PX
    if not solder:
        cv.text(20, 30, "ハブの実体配線図（部品面から見た図）", 18, attrs=' font-weight="bold"')
        sub = ["色の実線は部品面を通す被覆線。灰の破線ははんだ面の裸線（スズめっき線）、橙の破線ははんだ面の 1 ピッチの橋。",
               "秋月 B タイプ（95×72 mm）を実寸で描いた。穴は 36×27 の格子に 960 個（図面 p518.pdf で確認）。列は左から 1〜36、行は上から 1〜27。",
               "はんだ付けは、はんだ面から見た図（hub-wiring-solder.svg、左右反転）を見て行う。"]
    else:
        cv.text(20, 30, "ハブの実体配線図（はんだ面から見た図、左右反転）", 18, attrs=' font-weight="bold"')
        sub = ["基板を裏返して見た向き。列 1 が右端、列 36 が左端。行は部品面の図と同じく上から 1〜27。",
               "灰の実線は裸線（スズめっき線）、橙は 1 ピッチの橋。色の点は、部品面から差した被覆線の端。",
               "破線は部品面にある部品の位置（参考）。文字は反転していない。"]
    for i, s in enumerate(sub):
        cv.text(20, 52 + i * 18, s, 12, attrs=' fill="#555"')
    cv.add(f'<rect x="{cv.bx}" y="{cv.by}" width="{bw}" height="{bh}" rx="4" fill="#f3ead2" '
           'stroke="#a1887f" stroke-width="2"/>')
    for c in range(1, COLS + 1):
        cv.text(cv.x(c), cv.by - 6, str(c), 9, "middle", ' fill="#8d6e63"')
    for r in range(1, ROWS + 1):
        if solder:
            cv.text(cv.bx - 6, cv.y(r) + 3, str(r), 9, "end", ' fill="#8d6e63"')
        else:
            cv.text(cv.bx + bw + 6, cv.y(r) + 3, str(r), 9, "start", ' fill="#8d6e63"')
    for c in range(1, COLS + 1):
        for r in range(1, ROWS + 1):
            if (c, r) not in NO_HOLE:
                cv.add(f'<circle cx="{cv.x(c):.1f}" cy="{cv.y(r):.1f}" r="3.2" fill="#fff" stroke="#c8b98f"/>')
    for m in MOUNTS:
        cv.add(f'<circle cx="{cv.x(m[0]):.1f}" cy="{cv.y(m[1]):.1f}" r="{MOUNT_KEEP * PX}" fill="none" '
               'stroke="#8d6e63" stroke-dasharray="3,3"/>')
        cv.add(f'<circle cx="{cv.x(m[0]):.1f}" cy="{cv.y(m[1]):.1f}" r="{MOUNT_R * PX}" fill="#fff" '
               'stroke="#5d4037" stroke-width="2"/>')

    ghost = ' fill="none" stroke="#6d4c41" stroke-dasharray="4,3"'
    # parts
    body = {p: b for p, *b in bodies}
    cv.box(*body["U1"], 'rx="6" ' + ('fill="#1e88e5" fill-opacity="0.18" stroke="#0d47a1" stroke-width="2"'
                                     if not solder else ghost[1:]))
    for pc in (U1_LC, U1_RC):
        cv.box(pc - 0.45, U1_R0 - 0.45, pc + 0.45, U1_R0 + 11.45,
               'fill="#424242" fill-opacity="0.25"' if not solder else ghost[1:])
    mid = (cv.x(U1_LC) + cv.x(U1_RC)) / 2
    for i, s in enumerate(["U1", "ADA-2717", "TCA9548A", "ソケットに挿す"]):
        cv.text(mid, cv.y(5.4) + i * 15, s, 11 if i == 0 else 10, "middle", ' font-weight="bold"')
    for pc, names in ((U1_LC, U1_LEFT), (U1_RC, U1_RIGHT)):
        inward = 1 if cv.x(pc) < mid else -1
        for i, n in enumerate(names):
            cv.text(cv.x(pc) + inward * 10, cv.y(U1_R0 + i) + 3.5, n, 9, "start" if inward > 0 else "end",
                    ' fill="#888"' if n[-1].isdigit() and (n[0] == "A" or int(n[-1]) >= N_CH) else "")
    cv.box(*body["C1"], 'rx="4" ' + ('fill="#ffcc80" stroke="#e65100"' if not solder else ghost[1:]))
    cv.text(cv.x(C1_MID[0]) + (12 if not solder else -12), cv.y(min(r for _, r in C1_HOLES) - 1) - 9, "C1 10 µF", 10,
            "start" if not solder else "end", ' fill="#e65100"')
    for name, c in terminals:
        cv.box(*body[name], 'rx="3" ' + ('fill="#43a047" fill-opacity="0.35" stroke="#1b5e20"'
                                         if not solder else ghost[1:]))

    # bare wire
    for run in bare:
        colour = C_BRIDGE if len(holes_on(run)) == 2 else C_BARE
        style = 'stroke-width="3" stroke-dasharray="5,3"' if not solder else 'stroke-width="4.5" stroke-linecap="round"'
        cv.add(f'<polyline points="{cv.pts(run)}" fill="none" stroke="{colour}" {style} stroke-linejoin="round"/>')
    dot = lambda h, attrs: cv.add(f'<circle cx="{cv.x(h[0]):.1f}" cy="{cv.y(h[1]):.1f}" {attrs}/>')
    if solder:
        for h in pins:
            dot(h, 'r="5.5" fill="#cfd8dc" stroke="#455a64" stroke-width="1.5"')
        for name, val, h1, h2, bh_ in resistors:
            dot(bh_, f'r="{R_PART[val][1] / 2 * PX:g}" fill="none" stroke="#6d4c41" stroke-dasharray="3,2"')
        for name, net, colour, pts in insulated:
            for p in (pts[0], pts[-1]):
                dot(p, f'r="5.5" fill="{colour}" stroke="#fff" stroke-width="1.5"')
    else:
        for name, net, colour, pts in insulated:
            cv.add(f'<polyline points="{cv.pts(pts)}" fill="none" stroke="{colour}" stroke-width="2.4" '
                   'stroke-linejoin="round"/>')
        for name, val, h1, h2, bh_ in resistors:
            cv.add(f'<line x1="{cv.x(h1[0]):.1f}" y1="{cv.y(h1[1]):.1f}" x2="{cv.x(h2[0]):.1f}" '
                   f'y2="{cv.y(h2[1]):.1f}" stroke="#757575" stroke-width="2"/>')
        for h in pins:
            dot(h, 'r="4.5" fill="#424242"')
        for name, val, h1, h2, bh_ in resistors:      # the body stands on top of its hole
            dot(bh_, f'r="{R_PART[val][1] / 2 * PX:g}" fill="{R_FILL[val]}" stroke="#795548"')
        for name, net, colour, pts in insulated:
            for p in (pts[0], pts[-1]):
                dot(p, f'r="4" fill="#fff" stroke="{colour}" stroke-width="2.5"')
            gc, gr, anchor, dx, dy = label_spot(name, pts)
            cv.text(cv.x(gc) + dx, cv.y(gr) + dy, name[1:], 9, anchor, f' font-weight="bold" fill="{colour}"{HALO}')
    for name, val, h1, h2, bh_ in resistors:
        cv.text(cv.x(bh_[0]), cv.y(bh_[1]) + 3.5, name[2], 9, "middle", ' font-weight="bold"')
    for name, c in terminals:
        x0, y0, x1, y1 = body[name]
        for j in range(TB_POLES):
            p = pins[(c + j, FRONT)][0].split(".")[1]
            cv.text(cv.x(c + j), cv.y(FRONT - 0.5) + 4, p, 10, "middle", f' font-weight="bold" fill="#1b5e20"{HALO}')
        cv.text((cv.x(x0) + cv.x(x1)) / 2, cv.y(BACK + 1.3), f"{name}（ch{name[1:]}）", 11, "middle",
                f' font-weight="bold"{HALO}')

    # J1: a square in the wire colour marks each hole; the label sits in the margin on
    # the J1 side, with a leader that stops before column 1 so it hides no bare wire.
    side = -1 if not solder else 1
    edge = cv.bx if not solder else cv.bx + bw
    for i, (net, mb, colour, _) in enumerate(J1):
        x, y = cv.x(J1_C), cv.y(2 + i)
        cv.add(f'<rect x="{x - 8:.1f}" y="{y - 8:.1f}" width="16" height="16" fill="none" stroke="{colour}" stroke-width="2.5"/>')
        cv.add(f'<line x1="{edge + side * 26:.1f}" y1="{y:.1f}" x2="{cv.x(1) + side * 10:.1f}" y2="{y:.1f}" '
               f'stroke="{colour}" stroke-width="2"/>')
        cv.text(edge + side * 30, y + 4, f"{net} ← M-Bus {mb}", 10, "end" if not solder else "start",
                ' font-weight="bold"')
    cv.text(edge + side * 30, cv.y(1) - 2, "J1（M-Bus へ 5 本）", 11, "end" if not solder else "start",
            ' font-weight="bold" fill="#6a1b9a"')

    lx = cv.bx + bw + (40 if not solder else 175)
    if not solder:
        legend(cv, lx)
    else:
        solder_legend(cv, lx)
    return cv.finish(ROOT / "docs" / ("hub-wiring-solder.svg" if solder else "hub-wiring.svg"))


def legend(cv, lx):
    """Draw the component-side legend, notes and the M-Bus panel.

    Args:
        cv: The component-side canvas.
        lx: Left x of the legend column.
    """
    cv.text(lx, 140, "凡例", 12, attrs=' font-weight="bold"')
    items = [("line", C_BARE, True, "はんだ面の裸線（バス・行の配線）"),
             ("line", C_BRIDGE, True, "はんだ面の 1 ピッチの橋"),
             ("line", C_3V3, False, "3V3 の被覆線（W3V3）"),
             ("line", C_SD, False, "SDA 系の被覆線（SDk）"),
             ("line", C_SC, False, "SCL 系の被覆線（SCk）"),
             ("ring", C_SD, False, "被覆線の端。はんだ面で裸線か橋に付ける"),
             ("dot", "#424242", False, "部品の足"),
             ("square", "#d32f2f", False, "J1 の線を差す穴（枠の色は線の色）")]
    for i, (kind, colour, dash, s) in enumerate(items):
        y = 162 + i * 20
        if kind == "line":
            d = ' stroke-dasharray="5,3"' if dash else ""
            cv.add(f'<line x1="{lx}" y1="{y}" x2="{lx + 30}" y2="{y}" stroke="{colour}" stroke-width="3"{d}/>')
        elif kind == "ring":
            cv.add(f'<circle cx="{lx + 15}" cy="{y}" r="4" fill="#fff" stroke="{colour}" stroke-width="2.5"/>')
        elif kind == "square":
            cv.add(f'<rect x="{lx + 7}" y="{y - 8}" width="16" height="16" fill="none" stroke="{colour}" stroke-width="2.5"/>')
        else:
            cv.add(f'<circle cx="{lx + 15}" cy="{y}" r="4.5" fill="{colour}"/>')
        cv.text(lx + 38, y + 4, s, 11)
    notes = ["端子台 T（TB401-1-4-E、6 個）の極は左から G=GND、D=SDA、C=SCL、3=3V3（Vk）",
             "4 芯ケーブルの色は G 黒、D 白、C 緑、3 赤。Grove の線は D 黄、C 白",
             "抵抗は立てる。丸が本体、線は曲げた裸のリードで、3 本とも 19 行の Vk へ",
             "黄の R?A・R?B: 2.2 kΩ 1/6 W。SDk・SCk から Vk（100 Ω の後ろ）へ引く",
             "桃の R?C: 100 Ω 1/4 W。18 行の 3V3 バスから Vk へ。ch ごとの電流制限",
             "プルアップは 3V3 バスへ引かない。信号の High がセンサの VDD を超えないため",
             "U1 は 1×12 のピンソケット 2 本に挿す。初回の通電では抜いておく",
             "被覆線は U1 のピン穴に入れない。12 列・20 列から出し、はんだ面で U1 へ渡す",
             "U1 の A0〜A2 はつながない（基板上でプルダウン済み、アドレス 0x70）",
             "ch6・ch7（U1 右列の上 4 本）は使わない。保護がないので線を直接つながない",
             "四隅は取付穴 φ3.2（上下左右の隣に穴はない）。点線の円の中は使わない",
             "J1 の線の番号は CoreS3 SE の M-Bus のピン番号（下の図）",
             "Unit RTC はこの基板につながない。Port A に付属ケーブルで直挿し"]
    for i, s in enumerate(notes):
        cv.text(lx, 336 + i * 19, s, 11)
    # M-Bus plug seen from its solder side (= CoreS3 SE seen from the bottom)
    use = {mb: (net, colour) for net, mb, colour, _ in J1}
    use.update({21: ("P5 用に空ける", "#90a4ae"), 22: ("P5 用に空ける", "#90a4ae"),
                MBUS_NEVER[0]: ("ESP32 のリセット。つながない", "#c62828")})
    ux, uy, dp = lx + 170, 630, 21
    cv.text(lx, uy - 44, "J1 の相手: M-Bus 2×15（2.54 mm）", 12, attrs=' font-weight="bold"')
    cv.text(lx, uy - 26, "CoreS3 SE を底面から見た並び（= 差すヘッダを、はんだ側から見た並び）", 10, attrs=' fill="#555"')
    cv.add(f'<rect x="{ux - 14}" y="{uy - 12}" width="{dp + 28}" height="{15 * dp + 2}" rx="4" '
           'fill="#eceff1" stroke="#455a64"/>')
    for n in range(1, 31):
        c, r = (n - 1) % 2, (n - 1) // 2
        x, y = ux + c * dp, uy + r * dp
        u = use.get(n)
        ring = ' stroke="#c62828" stroke-width="3"' if n == MBUS_NEVER[0] else ' stroke="#455a64"'
        fill = "#fff" if n == MBUS_NEVER[0] or not u else u[1]
        cv.add(f'<circle cx="{x}" cy="{y}" r="6" fill="{fill}"{ring}/>')
        s = f"{n} {MBUS[n - 1]}" + (f" → {u[0]}" if u else "")
        cv.text(x - 20 if c == 0 else x + 20, y + 4, s, 10, "end" if c == 0 else "start",
                ' font-weight="bold"' if u else ' fill="#888"')
    for i, s in enumerate(["色は J1 の線の色の提案（黒 GND、赤 3V3、黄 SDA、白 SCL、紫 RST）",
                           "1 番ピンの位置は実物の印で確かめる"]):
        cv.text(lx, uy + 15 * dp + 8 + i * 16, s, 10, attrs=' fill="#555"')


def solder_legend(cv, lx):
    """Draw the solder-side legend and notes.

    Args:
        cv: The solder-side canvas.
        lx: Left x of the legend column.
    """
    cv.text(lx, 140, "凡例", 12, attrs=' font-weight="bold"')
    items = [("line", C_BARE, "裸線（スズめっき線）"), ("line", C_BRIDGE, "1 ピッチの橋"),
             ("dot", C_SD, "被覆線 SDk の端"), ("dot", C_SC, "被覆線 SCk の端"), ("dot", C_3V3, "被覆線 W3V3 の端"),
             ("pad", "#cfd8dc", "部品の足のはんだ"), ("square", "#d32f2f", "J1 の線の穴（枠の色は線の色）"),
             ("ghost", "", "部品面の部品の位置")]
    for i, (kind, colour, s) in enumerate(items):
        y = 162 + i * 20
        if kind == "line":
            cv.add(f'<line x1="{lx}" y1="{y}" x2="{lx + 30}" y2="{y}" stroke="{colour}" stroke-width="4.5" stroke-linecap="round"/>')
        elif kind == "dot":
            cv.add(f'<circle cx="{lx + 15}" cy="{y}" r="5.5" fill="{colour}"/>')
        elif kind == "pad":
            cv.add(f'<circle cx="{lx + 15}" cy="{y}" r="5.5" fill="{colour}" stroke="#455a64" stroke-width="1.5"/>')
        elif kind == "square":
            cv.add(f'<rect x="{lx + 7}" y="{y - 8}" width="16" height="16" fill="none" stroke="{colour}" stroke-width="2.5"/>')
        else:
            cv.add(f'<rect x="{lx}" y="{y - 7}" width="30" height="14" fill="none" stroke="#6d4c41" stroke-dasharray="4,3"/>')
        cv.text(lx + 38, y + 4, s, 11)
    notes = ["J1 は右上、U1 は中央の上、端子台は下に並ぶ。",
             "列番号は右から 1〜36。部品面の図と左右が逆になる。",
             "被覆線は部品面から差し、心線をこの面で裸線か橋にはんだ付けする。",
             "U1 の横の橙の橋は、12 列・20 列の被覆線を U1 のピンへつなぐ。",
             "25 行の GND の裸線は、端子台の前（24 行）と後ろ（26 行）の",
             "ピンの間を通る。はんだが隣のピンに流れないよう少なめに付ける。",
             "付け終えたら、hub-wiring.md の「通電前の抵抗チェック」を当たる。"]
    for i, s in enumerate(notes):
        cv.text(lx, 336 + i * 19, s, 11)


ROOT = Path(__file__).resolve().parent.parent
svgs = [draw(mirror=False), draw(mirror=True)]

# ---- Markdown ----------------------------------------------------------------------
md = []          # lines of docs/hub-wiring.md
emit = md.append


def hole(h):
    c, r = h
    return f"({c},{r})" + (f" {pins[h][0]}" if h in pins else "")


def where(h, run):
    """Name a hole on a bare run by what else meets it there.

    Args:
        h: The hole.
        run: Index of the bare run being described, which is left out.

    Returns:
        "(col,row)" followed by the part pin, insulated wire end or other bare run there.
    """
    tags = [pins[h][0]] if h in pins else []
    tags += [f"{wire_ends[h]} の端"] if h in wire_ends else []
    for i in sorted(bare_holes.get(h, ())):
        if i != run:
            tags.append(f"B{i + 1} の" + ("端" if h in (bare[i][0], bare[i][-1]) else "途中"))
    return f"({h[0]},{h[1]})" + (" " + "・".join(tags) if tags else "")


def fmt_ohm(v):
    if v is None:
        return "開放"
    if v < 0.5:
        return "0 Ω"
    return f"{v:.0f} Ω" if v < 1000 else f"{v / 1000:.3g} kΩ"


def net_of(h):
    return groups[find(h)][0][1] if find(h) in groups else "?"


body = {p: b for p, *b in bodies}
emit("# ハブの配線表\n")
emit("`python3 tools/hub_wiring.py` が出力する。手で直さない。穴は（列, 行）で、列は左から、行は上から数える。")
emit("図は [部品面から見た図](hub-wiring.svg) と [はんだ面から見た図（左右反転）](hub-wiring-solder.svg)。")
emit("被覆線は部品面、裸線と 1 ピッチの橋ははんだ面を通す。T?.x' は端子台の後ろのピン（前のピンと同じ極）。\n")

emit("## 前提\n")
emit(f"- 基板は秋月 B タイプ（95×72 mm、AK1H008A）。穴は {COLS}×{ROWS} の格子に {EXPECT_HOLES} 個"
     "（秋月の図面 p518.pdf で確認。https://akizukidenshi.com/goodsaffix/p518.pdf）。")
emit(f"- 四隅の格子点 {'・'.join(f'({c},{r})' for c, r in MOUNTS)} は取付穴 φ3.2"
     f"（中心は基板の左端・下端から {MOUNT_EDGE:.2f} mm、間隔 89×66 mm）。その上下左右の "
     f"{'・'.join(f'({c},{r})' for c, r in sorted(NO_HOLE - set(MOUNTS)))} には穴がない。"
     f"取付穴の中心から {MOUNT_KEEP:g} mm 以内の穴も使わない（M3 のスペーサ・座金）。")
emit(f"- 端子台 TB401-1-4-E は本体 {TB_W:.1f}×{TB_DEPTH} mm。本体は 1 番ピンの左に {TB_LEFT} mm、"
      f"4 番ピンの右に {TB_RIGHT} mm、前のピンの前に {TB_FRONT} mm、後ろのピンの後ろに {TB_BACK:.2f} mm 出る。")
emit(f"- 端子台は 5 穴おきに 6 個並べる。隣の本体とは突き当たる（すき間 {min(gaps):+.2f} mm は図面の寸法の丸め）。"
     f"本体の後ろの端は基板の下端の {floor_to(-overhang, 2):.2f} mm 内側（{ROWS} 行は下端から {MOUNT_EDGE:.2f} mm、図面の値）。")
emit("- 端子台の足（0.7×0.8 mm）に対し、図面の推奨穴は φ1.2、基板の穴は φ1.0。まず差してみて、入らなければ φ1.2 でさらう"
     "（ガラス繊維の粉が出るので、鳥のいない部屋で）。")
emit(f"- 抵抗は立てて付ける。2.2 kΩ（R?A・R?B）は {R_PART[2200][0]}（本体 φ{R_PART[2200][1]} mm ほど）、"
     f"100 Ω（R?C）は {R_PART[100][0]}（φ{R_PART[100][1]} mm 以下として配置）。本体は表の「本体」の穴の上に立て、"
     "もう一方のリードを本体の上で曲げて隣の穴に入れる。")
emit(f"- 曲げたリードは裸なので、3 本ともその ch の Vk（{VROW} 行）の穴に入る向きにした。隣どうしが触れても同じネットで、"
     "短絡にならない。表の「本体」と逆の穴に立てない。")
emit("- U1 は 1×12 のピンソケット 2 本に挿す。U1 の ch6・ch7（(19,2)〜(19,5)）は使わない。"
      "100 Ω もプルアップもないので、線を直接つながない。点を増やすときは、保護の部品・電源・ソフトを含めて別に設計する（SPEC D2）。\n")

emit("## 部品の位置\n")
emit("| 部品 | 値・型番 | 穴 |")
emit("|---|---|---|")
emit(f"| U1 | ADA-2717（TCA9548A）、1×12 ピンソケット 2 本 | 左列 ({U1_LC},{U1_R0})〜({U1_LC},{U1_R0 + 11})、"
      f"右列 ({U1_RC},{U1_R0})〜({U1_RC},{U1_R0 + 11}) |")
emit("| J1 | M-Bus への線 5 本 | " + "、".join(f"({J1_C},{2 + i}) {net}（M-Bus {mb}、{cn}）"
                                          for i, (net, mb, _, cn) in enumerate(J1)) + " |")
emit(f"| C1 | 10 µF セラミック | {hole(C1_HOLES[0])}、{hole(C1_HOLES[1])} |")
for k, (name, c) in enumerate(terminals):
    for rn, val, h1, h2, bh_ in sorted(r for r in resistors if r[0].startswith(f"R{k}")):
        lead = h2 if bh_ == h1 else h1
        emit(f"| {rn} | {fmt_ohm(val)} {R_PART[val][0]} | {hole(h1)}、{hole(h2)}。"
             f"本体は ({bh_[0]},{bh_[1]})、曲げたリードは ({lead[0]},{lead[1]}) へ |")
    x0, y0, x1, y1 = body[name]
    emit(f"| {name} | TB401-1-4-E | 前 ({c},{FRONT})〜({c + 3},{FRONT})、後ろ ({c},{BACK})〜({c + 3},{BACK})。"
          f"本体は列 {x0:.2f}〜{x1:.2f}、行 {y0:.2f}〜{y1:.2f} |")

emit("\n## 被覆線（部品面）\n")
emit("始点が 12 列・20 列の線は、はんだ面で隣の U1 のピンへ 1 ピッチの橋を渡す（裸線の表にある）。\n")
emit("| 線 | ネット | 始点 | 終点 |")
emit("|---|---|---|---|")
for name, net, _, pts in insulated:
    a, b = pts[0], pts[-1]
    nb = [h for h in ((a[0] + 1, a[1]), (a[0] - 1, a[1])) if h in pins and pins[h][0].startswith("U1.")]
    start = f"({a[0]},{a[1]})" + (f"、橋で {hole(nb[0])} へ" if nb else f"、{net} の裸線")
    emit(f"| {name} | {net} | {start} | ({b[0]},{b[1]})、{net} の裸線 |")

emit("\n## 裸線（はんだ面）\n")
emit("曲がる裸線は、まっすぐな区間ごとに 1 行にした。B2-1、B2-2 のように同じ番号の行は 1 本の線。\n")
emit("| 裸線 | ネット | 始点 | 終点 | 途中で触れる穴 |")
emit("|---|---|---|---|---|")
for i, run in enumerate(bare):
    net = net_of(run[0])
    for j, (p, q) in enumerate(zip(run, run[1:]), start=1):
        sid = f"B{i + 1}" + (f"-{j}" if len(run) > 2 else "")
        inner = [where(h, i) for h in holes_on([p, q])[1:-1]]
        via = "、".join(w for w in inner if " " in w)
        emit(f"| {sid} | {net} | {where(p, i)} | {where(q, i)} | {via or '—'} |")

emit("\n## 通電前の抵抗チェック\n")
emit("はんだ付けを終えたら、通電の前に当たる。状態は、J1 の 5 本を CoreS3 から外し、U1 をソケットから抜き、"
      "センサをつながない。")
emit(f"テスタの抵抗レンジで、端子台の極は前のピン（{FRONT} 行）を当てる。3V3 は J1 の 3V3 の穴 ({REF['3V3'][0]},{REF['3V3'][1]})、"
      f"GND は J1 の GND の穴 ({REF['GND'][0]},{REF['GND'][1]}) を当てる。")
emit("値は配線から計算した。抵抗の誤差（±5 %）を外れたら、その極のまわりのはんだ面を見る。")
emit(f"GND の裸線（{GNDBUS} 行）は、端子台の前後のピンの間を通る。D-G・C-G・3-G が開放なら、そこにはんだのブリッジはない。\n")
emit("| 端子 | " + " | ".join(f"{a}-{b}" for a, b in PROBES) + " |")
emit("|---|" + "---|" * len(PROBES))
for tname, row in readings:
    emit(f"| {tname} | " + " | ".join(fmt_ohm(v) + ("※" if via_c1 else "") for v, via_c1 in row) + " |")
emit("\n※ C1（10 µF）を通る経路がある。C1 が充電される間は表示が上がっていき、やがて OL（測定範囲外）になる。"
      "かかる時間はテスタによって違う。途中で止まれば短絡を疑う。\n")
emit("J1 の 5 本（" + "・".join(n for n, *_ in J1) + "）は、どの 2 本の間も開放。"
      + "、".join(f"{a}-{b}" for a, b, c1 in j1_pairs if c1) + " は C1 の充電で表示が上がっていく。")

emit("\n### U1 のソケット\n")
emit(f"U1 を抜いたまま、ソケットの隣どうしのピンを当てる。{U1_LC - 1} 列・{U1_RC + 1} 列の橋（例: SD0 の "
     f"({starts['SD0'][0]},{starts['SD0'][1]})–({U1_LC},{starts['SD0'][1]})）は、ソケットのピンの隣にある。"
     "表と違えば、その 2 本のまわりのはんだを見る。開放のはずの所で値が出たら、未使用のピン（A0〜A2、ch6・ch7）との短絡を疑う。\n")
emit(f"| 左列（{U1_LC} 列） | 値 | 右列（{U1_RC} 列） | 値 |")
emit("|---|---|---|---|")
for (la, lb, lv, lc), (ra, rb, rv, rc) in zip(*socket):
    emit(f"| {la}–{lb} | {fmt_ohm(lv)}{'※' if lc else ''} | {ra}–{rb} | {fmt_ohm(rv)}{'※' if rc else ''} |")
emit("\n### M-Bus のヘッダ\n")
emit("J1 の 5 本をはんだ付けした 2×15 のヘッダを、CoreS3 から抜いたまま当てる。使うピンと、その上下・横・斜めのピンの間は、"
     "どれも開放のはず。抜いてあれば、GND の名前のピン（1・3・5 番）どうしもつながっていない。")
emit(f"{MBUS_NEVER[0]} 番（{MBUS_NEVER[1]}）は ESP32 のリセット。8 番（RST）とつながると、RESET のパルスのたびに CoreS3 が"
     "再起動する。とくに確かめる。使う 5 本どうしは、上の J1 の行で見る。\n")
emit("| 使うピン | 線 | 開放のはずのピン |")
emit("|---|---|---|")
for mb, net, cname, near in header:
    emit(f"| {mb} {MBUS[mb - 1]} | {net}（{cname}） | "
         + "、".join(f"**{n} {MBUS[n - 1]}**" if n == MBUS_NEVER[0] else f"{n} {MBUS[n - 1]}" for n in near) + " |")

emit("\n## 検査\n")
emit("生成のたびに次を検査する。1 つでも外れたら、図も表も書き換えない（前の 3 ファイルが残る）。\n")
for s in checked:
    emit(f"- {s}")
outputs = [*svgs, (ROOT / "docs" / "hub-wiring.md", "\n".join(md) + "\n")]
staged = []
for path, text in outputs:      # every check has passed: stage all three, then swap them in
    tmp = path.with_name(f".{path.name}.tmp")
    tmp.write_text(text, encoding="utf-8")
    staged.append((tmp, path))
for tmp, path in staged:
    os.replace(tmp, path)
print(f"検査: 穴 {len(pins)} 個、ネット {len(by_net)} 本、被覆線 {len(insulated)} 本、裸線 {len(bare)} 本。"
      + "。".join(checked) + "。")
print("書いた: " + "、".join(str(path.relative_to(ROOT)) for path, _ in outputs))
