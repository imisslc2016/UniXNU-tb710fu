#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build an optional Panel Editor collection and SVG preview without installing it."""

import argparse
import hashlib
import html
import plistlib
import re
import string
import uuid
import zipfile
from pathlib import Path


TIMESTAMP = (2026, 12, 27, 0, 0, 0)
NAMESPACE = uuid.UUID("04ee29c5-c142-48d8-9741-648da86287cb")
SYSTEM_PANEL = "ACSH.systemPanel.dynamic.bestKB"
INFO = "Info.plist"
DEFINITIONS = "Resources/PanelDefinitions.plist"
ASSETS = "Resources/AssetIndex.plist"
PAGES = {"abc": "英文", "ABC": "大写", "#+=": "符号", "123": "数字"}
RECT = re.compile(r"\{\{(-?\d+), (-?\d+)\}, \{(-?\d+), (-?\d+)\}\}")


class Layout:
    """Keep IDs stable and disjoint when both collections are imported together."""

    def __init__(self, pin_pad=False):
        self.pin_pad = pin_pad
        self.pages = {"PIN": "大号数字", **PAGES} if pin_pad else PAGES
        self.title = "PIN 键盘" if pin_pad else "触摸键盘"
        self.bundle_name = "TB710FU PIN" if pin_pad else "TB710FU Touch"
        self.bundle_id = "org.unixnu.tb710fu.pinpanels" if pin_pad else "org.unixnu.tb710fu.touchpanels"
        self.namespace = uuid.uuid5(NAMESPACE, self.bundle_name) if pin_pad else NAMESPACE
        self.panel_ids = {page: "Panel." + self.identifier(page) for page in self.pages}

    def identifier(self, name):
        return str(uuid.uuid5(self.namespace, name)).upper()

    def target(self, label):
        if label == "系统":
            return SYSTEM_PANEL
        return self.panel_ids["abc" if label == "键盘" else label]


TOUCH = Layout()
PIN = Layout(pin_pad=True)

# macOS ANSI positions. Each printable key uses one event, optionally shifted.
PLAIN = "1234567890qwertyuiopasdfghjklzxcvbnm-=[]\\;',./" + chr(96)
SHIFTED = '!@#$%^&*()QWERTYUIOPASDFGHJKLZXCVBNM_+{}|:"<>?~'
POSITIONS = (
    18, 19, 20, 21, 23, 22, 26, 28, 25, 29,
    12, 13, 14, 15, 17, 16, 32, 34, 31, 35,
    0, 1, 2, 3, 5, 4, 38, 40, 37,
    6, 7, 8, 9, 11, 45, 46,
    27, 24, 33, 30, 42, 41, 39, 43, 47, 44, 50,
)
KEYS = {
    label: (code, flags)
    for row, flags in ((PLAIN, 256), (SHIFTED, 256 + 131072))
    for label, code in zip(row, POSITIONS, strict=True)
}
KEYS.update({"空格": (49, 256), "退格": (51, 256), "完成": (36, 256)})


def rows(page, pin_pad=False):
    """Return the five rows of (label, width in key units) for this page."""
    def equal(labels, width=1):
        return [(label, width) for label in labels]

    if page == "PIN":
        # Phone order. Only the separate Return key can submit a field.
        return [
            equal("123"), equal("456"), equal("789"), equal(("退格", "0", "完成")),
            equal(("键盘", "系统"), 1.5),
        ]

    if page == "123":
        footer = [("abc", 1.5), ("PIN", 1.5), ("空格", 2.5), ("系统", 2)] if pin_pad else (
            equal(("abc", "空格", "系统"), 2.5)
        )
        return [equal(row, 2.5) for row in ("789", "456", "123", ("退格", "0", "完成"))] + [footer]

    footer = [
        ("abc" if page == "#+=" else "#+=", 1.5), ("123", 1.5),
        ("空格", 4), ("系统", 1.5), ("完成", 1.5),
    ]
    if pin_pad:
        # Make room for one-tap return without moving the system or Return keys.
        footer[2:3] = [("PIN", 1.5), ("空格", 2.5)]
    if page == "#+=":
        return [
            equal("!@#$%^&*()"), equal("-=[]\\;',./"), equal('_+{}|:"<>?'),
            [(chr(96), 2), ("~", 2), ("abc", 3), ("退格", 3)],
            footer,
        ]

    change = str.upper if page == "ABC" else str.lower
    return [
        equal("1234567890"), equal(change("qwertyuiop")), equal(change("asdfghjkl")),
        [("ABC" if page == "abc" else "abc", 1.5), *equal(change("zxcvbnm")), ("退格", 1.5)],
        footer,
    ]


def button(layout, page, index, label, rect):
    seed = f"{page}.{index}"

    def action(kind, params):
        return {
            "ActionType": kind, "ActionParam": params, "ActionRecordedOffset": 0,
            "ID": "Action." + layout.identifier(seed + kind),
        }

    if label in KEYS:
        code, flags = KEYS[label]
        event = action("ActionPressKeyCode", {
            "KeyboardHWID": 46, "MacKeyCode": code, "Modifiers": flags, "UsesMacKeyCode": True,
        })
        command = action("ActionPerformKeyMacro", {"Events": [event]})
    else:
        command = action("ActionOpenPanel", {"PanelID": layout.target(label)})

    font = 22 if len(label) > 1 else 27
    if page == "PIN":
        font = 40 if label in string.digits else 26
    return {
        "ID": "Button." + layout.identifier(seed),
        "PanelObjectType": "Button",
        "DisplayText": label,
        "FontSize": font,
        "DisplayTextLocation": "DisplayInside",
        "Rect": "{{%d, %d}, {%d, %d}}" % rect,
        "Actions": [command],
    }


def preview(layout, objects):
    width, height = (744, 647) if layout.pin_pad else (1000, 491)
    first_page = next(iter(layout.pages.values()))
    svg = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}">',
        f'<rect width="{width}" height="{height}" fill="#ecf1f6" rx="26"/>',
        '<g font-family="PingFang SC, Microsoft YaHei, system-ui, sans-serif" fill="#14243c">',
        f'<text x="54" y="46" font-size="23" font-weight="600">TB710FU  ·  {layout.title}</text>',
        f'<text x="{width - 54}" y="44" text-anchor="end" font-size="16" fill="#506684">'
        f'布局预览   /   {first_page}</text>',
    ]
    for obj in objects:
        label = obj["DisplayText"]
        x, y, width, height = map(int, RECT.fullmatch(obj["Rect"]).groups())
        color = "#fff" if len(label) == 1 or label == "空格" else "#d5e0ed"
        ink = "#14243c"
        if label == "完成":
            color, ink = "#205fc5", "#fff"
        baseline = y + 79 + height // 2 + (obj["FontSize"] // 3 if layout.pin_pad else 8)
        svg.append(
            f'<rect x="{x + 54.0}" y="{y + 79}" rx="12" width="{width}" height="{height}" fill="{color}"/>'
        )
        svg.append(
            f'<text x="{x + 54 + width / 2}" y="{baseline}" text-anchor="middle" '
            f'font-size="{obj["FontSize"]}" fill="{ink}">{html.escape(label)}</text>'
        )
    svg.append("</g></svg>")
    return "\n".join(svg)


def build(layout=TOUCH):
    panels = {}
    for order, (page, name) in enumerate(layout.pages.items()):
        objects = []
        if page == "PIN":
            page_width, unit, step, gap = 648, 216, 108, 12
        else:
            page_width, unit, step, gap = (675 if page == "123" else 900), 90, 76, 8
        for row_index, row in enumerate(rows(page, layout.pin_pad)):
            span = unit * sum(weight for _, weight in row)
            x = (page_width - span) / 2
            for label, weight in row:
                rect = (int(x), row_index * step, int(weight * unit - gap), step - gap)
                objects.append(button(layout, page, len(objects), label, rect))
                x += weight * unit

        panel_id = layout.panel_ids[page]
        panels[panel_id] = {
            "ID": panel_id,
            "Name": layout.title + " · " + name,
            "ProductSupportType": "VirtualKeyboard",
            "DisplayOrder": order,
            "GlidingLensSize": 5,
            "HasTransientPosition": False,
            "ScanStyle": 0,
            "HideMinimize": False,
            "HideSwitchDockContextualButtons": False,
            "UsesPinnedResizing": False,
            "ShowPanelLocationString": "CustomPanelList",
            "HideSwitchDock": False,
            "HideHome": False,
            "HideTitlebar": False,
            "HidePanelAdjustments": False,
            "ScreenPosition": "Relative",
            "PanelObjects": objects,
        }

    info = {
        "ASCConfigurationDisplayName": "TB710FU " + layout.title,
        "ASCConfigurationIdentifier": layout.identifier("TB710FU"),
        "ASCConfigurationProductSupportType": "VirtualKeyboard",
        "ASCConfigurationVersion": "7.1",
        "CFBundleDevelopmentRegion": "zh_CN",
        "CFBundleIdentifier": layout.bundle_id,
        "CFBundleName": layout.bundle_name,
        "CFBundleShortVersionString": "2.0",
        "CFBundleVersion": "383",
    }
    toolbar = {"ToolbarIdentifiersAfterBasePanel": [], "ToolbarIdentifiersPriorToBasePanel": []}
    # Panel Editor reports "newer version 0" when the empty asset index is missing.
    files = {
        INFO: plistlib.dumps(info),
        DEFINITIONS: plistlib.dumps({"Panels": panels, "ToolbarOrdering": toolbar}),
        ASSETS: plistlib.dumps({}),
    }
    return files, preview(layout, next(iter(panels.values()))["PanelObjects"])


def require(condition, message):
    if not condition:
        raise ValueError(message)


def verify(files, layout=TOUCH):
    """Check the serialized XML independently of the output directory."""
    require(set(files) == {INFO, DEFINITIONS, ASSETS}, "Expected exactly three property lists")
    require(plistlib.loads(files[ASSETS], fmt=plistlib.FMT_XML) == {}, "Expected an empty asset index")
    info = plistlib.loads(files[INFO], fmt=plistlib.FMT_XML)
    require(info["ASCConfigurationVersion"] == "7.1"
            and info["ASCConfigurationIdentifier"] == layout.identifier("TB710FU")
            and info["CFBundleIdentifier"] == layout.bundle_id
            and info["ASCConfigurationProductSupportType"] == "VirtualKeyboard"
            and info["CFBundleShortVersionString"] == "2.0"
            and info["CFBundleVersion"] == "383", "Unexpected panel version or product")

    panels = plistlib.loads(files[DEFINITIONS], fmt=plistlib.FMT_XML)["Panels"]
    require(set(panels) == set(layout.panel_ids.values()), "Unexpected panel IDs")
    seen = set()
    keys = set()
    graph = {}
    for order, (page, panel_id) in enumerate(layout.panel_ids.items()):
        panel = panels[panel_id]
        require(panel["ID"] == panel_id and panel["DisplayOrder"] == order
                and panel["ProductSupportType"] == "VirtualKeyboard"
                and panel["ShowPanelLocationString"] == "CustomPanelList", f"Invalid panel {page}")
        expected = [label for row in rows(page, layout.pin_pad) for label, _ in row]
        objects = panel["PanelObjects"]
        require([obj["DisplayText"] for obj in objects] == expected, f"Unexpected keys on {page}")
        if page == "PIN":
            require(expected == [*string.digits[1:], "退格", "0", "完成", "键盘", "系统"],
                    "Unexpected PIN keypad order")
            max_width, max_height = 636, 528
        else:
            max_width, max_height = (667 if page == "123" else 892), 372
        links = set()
        rects = []
        for index, obj in enumerate(objects):
            label = obj["DisplayText"]
            seed = f"{page}.{index}"
            require(obj["PanelObjectType"] == "Button" and obj["ID"] not in seen
                    and obj["ID"] == "Button." + layout.identifier(seed), "Invalid button ID")
            seen.add(obj["ID"])
            match = RECT.fullmatch(obj["Rect"])
            require(match, f"Malformed rectangle for {label}")
            x, y, w, h = map(int, match.groups())
            require(min(x, y) >= 0 and min(w, h) >= 64 and x + w <= max_width
                    and y + h <= max_height, f"Invalid bounds for {label}")
            if page == "PIN":
                require(h == 96 and w == (204 if index < 12 else 312), "Unexpected PIN key size")
            for left, top, right, bottom in rects:
                require(x + w <= left or x >= right or y + h <= top or y >= bottom,
                        f"Overlapping key {label} on {page}")
            rects.append((x, y, x + w, y + h))

            require(len(obj["Actions"]) == 1, f"Expected one action for {label}")
            action = obj["Actions"][0]
            require(action["ID"] == "Action." + layout.identifier(seed + action["ActionType"]),
                    f"Unexpected action ID for {label}")
            params = action["ActionParam"]
            if label in KEYS:
                require(action["ActionType"] == "ActionPerformKeyMacro"
                        and set(params) == {"Events"} and len(params["Events"]) == 1,
                        f"Expected one event for {label}")
                event = params["Events"][0]
                code, flags = KEYS[label]
                require(event["ID"] == "Action." + layout.identifier(seed + "ActionPressKeyCode")
                        and event["ActionType"] == "ActionPressKeyCode" and event["ActionParam"] == {
                    "KeyboardHWID": 46, "MacKeyCode": code, "Modifiers": flags, "UsesMacKeyCode": True,
                }, f"Unexpected keystroke for {label}")
                keys.add(label)
            else:
                target = layout.target(label)
                require(action["ActionType"] == "ActionOpenPanel" and params == {"PanelID": target},
                        f"Invalid panel link for {label}")
                links.add(target)
        require(SYSTEM_PANEL in links, f"No system keyboard link on {page}")
        if layout.pin_pad:
            back = "abc" if page == "PIN" else "PIN"
            require(layout.panel_ids[back] in links, f"Missing direct link from {page} to {back}")
        graph[panel_id] = links - {SYSTEM_PANEL}

    required = set(string.ascii_letters + string.digits + string.punctuation) | {"空格", "退格", "完成"}
    require(keys == required and len(seen) == (158 if layout.pin_pad else 140), "Incomplete keyboard")
    for start in graph:
        reachable = {start}
        pending = [start]
        while pending:
            for target in graph[pending.pop()] - reachable:
                reachable.add(target)
                pending.append(target)
        require(reachable == set(panels), f"Unreachable page from {start}")
    return len(seen)


def write_collection(output, layout=TOUCH):
    files, svg = build(layout)
    count = verify(files, layout)
    output.mkdir(parents=True, exist_ok=False)
    prefix = f"{layout.bundle_name}.ascconfig/Contents/"
    archive = output / (layout.bundle_name.replace(" ", "-") + ".zip")
    with zipfile.ZipFile(archive, "x") as bundle:
        for name, data in files.items():
            entry = zipfile.ZipInfo(prefix + name, TIMESTAMP)
            entry.create_system = 0  # Match the original Windows archive on other hosts.
            entry.external_attr = 0o100644 << 16
            bundle.writestr(entry, data, compress_type=zipfile.ZIP_DEFLATED)

    with zipfile.ZipFile(archive) as bundle:
        require(bundle.namelist() == [prefix + name for name in files], "Unexpected archive members")
        # Reading each complete entry checks its CRC before the byte comparison.
        for name, data in files.items():
            require(bundle.read(prefix + name) == data, f"Archive mismatch for {name}")

    with (output / "layout.svg").open("x", encoding="utf-8", newline="\r\n") as preview_file:
        preview_file.write(svg)
    print(f"PASS {len(layout.pages)} panels, {count} buttons, navigation, geometry and single-key actions")
    print(f"{hashlib.sha256(archive.read_bytes()).hexdigest()}  {archive.name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, metavar="DIR",
                        help="New directory for the collection ZIP and layout.svg")
    parser.add_argument("--pin-pad", action="store_true",
                        help="Build TB710FU-PIN.zip with a large numeric first page and four keyboard pages")
    args = parser.parse_args()
    try:
        write_collection(args.output, PIN if args.pin_pad else TOUCH)
    except FileExistsError as exc:
        parser.error(f"Refusing to overwrite an existing path: {exc.filename}")


if __name__ == "__main__":
    main()
