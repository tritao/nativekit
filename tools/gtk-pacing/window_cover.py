"""How much of a process tree's largest window other windows cover, on X11.

Muffin's source acknowledges the frames of a fully covered window from a timer of six refreshes, so gpu_clients.py samples
this while the command runs. It compares window rectangles only: transparency and window shapes are ignored.
"""

import re
import subprocess

GRID = 24


def _output(*command):
    try:
        return subprocess.run(command, capture_output=True, text=True, timeout=2).stdout
    except (OSError, subprocess.TimeoutExpired):
        return ""


def _descendants(root):
    children = {}
    for line in _output("ps", "-eo", "pid=,ppid=").splitlines():
        pid, parent = map(int, line.split())
        children.setdefault(parent, []).append(pid)
    found, pending = set(), [root]
    while pending:
        pid = pending.pop()
        found.add(pid)
        pending += children.get(pid, [])
    return found


def _geometry(window):
    text = _output("xwininfo", "-id", window)
    if "IsViewable" not in text:
        return None
    values = [re.search(name + r":\s+(-?\d+)", text) for name in
              ("Absolute upper-left X", "Absolute upper-left Y", "Width", "Height")]
    return tuple(int(value[1]) for value in values) if all(values) else None


def covered(root_pid):
    """(fraction covered, whether it is the active window), or None while the command shows no window."""
    stacking = re.findall(r"0x[0-9a-f]+", _output("xprop", "-root", "_NET_CLIENT_LIST_STACKING"))
    active = re.findall(r"0x[0-9a-f]+", _output("xprop", "-root", "_NET_ACTIVE_WINDOW"))
    pids, target, area = _descendants(root_pid), None, None
    for index, window in enumerate(stacking):
        match = re.search(r"= (\d+)", _output("xprop", "-id", window, "_NET_WM_PID"))
        if match and int(match[1]) in pids:
            geometry = _geometry(window)
            if geometry and (area is None or geometry[2] * geometry[3] > area[2] * area[3]):
                target, area = index, geometry
    if target is None:
        return None
    above = [geometry for geometry in map(_geometry, stacking[target + 1:]) if geometry]
    x, y, width, height = area
    points = [(x + (i + .5) * width / GRID, y + (j + .5) * height / GRID) for i in range(GRID) for j in range(GRID)]
    hidden = sum(any(a <= px < a + w and b <= py < b + h for a, b, w, h in above) for px, py in points)
    return round(hidden / len(points), 3), bool(active) and int(active[0], 16) == int(stacking[target], 16)
