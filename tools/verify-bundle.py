#!/usr/bin/env python3
# Copyright (C) 2026 Robert Amstadt
# SPDX-License-Identifier: GPL-3.0-only
"""Load an LV2 bundle with lilv and check it the way the device will.

    python3 tools/verify-bundle.py build-mod/lv2/sustain.lv2

This is the only check in the build that exercises the real discovery path.
mod-host and mod-ui both build a lilv world at process start and find plugins
through it, so a bundle that lilv cannot read is a bundle that silently does not
appear in the plugin browser - no error, no log line, just a missing pedal.
Turtle that "looks fine" and a modgui whose paths do not resolve both fail
exactly that way.

Driven through ctypes against liblilv-0.so.0 because Debian ships the runtime
library but no Python bindings. Only the ~20 entry points used below are
declared; nothing here is built for or run on the device.

The bundle holds two plugins - the mono pedal and the stereo one - sharing one
.so, so every check below runs once per plugin.

Checks:
  * the bundle parses and declares exactly the expected plugin URIs
  * port count, and every port's index / symbol / name / direction / type
  * control-port default, minimum and maximum
  * pprops:trigger on the two momentary ports
  * a modgui:gui block exists and every file it points at is present in the
    bundle (mod-ui drops the pedal UI and falls back to sliders otherwise)
  * the icon template's Mustache sections balance - see the comment on
    mustache_section_errors(), which is the one check here that guards a
    failure the server never sees at all

Exit status is 0 only if everything passes.
"""

import ctypes
import re
import os
import sys

LV2_CORE = "http://lv2plug.in/ns/lv2core#"
MODGUI = "http://moddevices.com/ns/modgui#"
RDFS = "http://www.w3.org/2000/01/rdf-schema#"
PPROPS = "http://lv2plug.in/ns/ext/port-props#"

# index, symbol, name, direction, type
#
# Control ports first, audio last, and identical for both plugins. A
# modgui:port block's lv2:index is the index among the CONTROL ports, so this
# ordering makes it equal to the lv2:index in the DSP TTL - checking the order
# here is what keeps that true.
CONTROL_PORTS = [
    (0, "capture",   "Capture",   "input", "control"),
    (1, "fade",      "Fade",      "input", "control"),
    (2, "fade_time", "Fade Time", "input", "control"),
    (3, "length",    "Length",    "input", "control"),
    (4, "tone",      "Tone",      "input", "control"),
    (5, "level",     "Level",     "input", "control"),
    (6, "smear",     "Smear",     "input", "control"),
]

MONO_PORTS = CONTROL_PORTS + [
    (7, "in",  "Input",  "input",  "audio"),
    (8, "out", "Output", "output", "audio"),
]

STEREO_PORTS = CONTROL_PORTS + [
    (7,  "input_left",   "Input Left",   "input",  "audio"),
    (8,  "input_right",  "Input Right",  "input",  "audio"),
    (9,  "output_left",  "Output Left",  "output", "audio"),
    (10, "output_right", "Output Right", "output", "audio"),
]

# symbol -> (default, minimum, maximum). Shared: the two pedals differ in their
# audio ports only, so a drift in the controls of one is a bug in that one.
EXPECTED_RANGES = {
    "capture":   (0.0, 0.0, 1.0),
    "fade":      (0.0, 0.0, 1.0),
    "fade_time": (2.0, 0.1, 10.0),
    "length":    (0.8, 0.2, 2.0),
    "tone":      (50.0, 0.0, 100.0),
    "level":     (80.0, 0.0, 100.0),
    "smear":     (55.0, 0.0, 100.0),
}

# Every plugin the bundle is expected to declare: (uri, ports, ranges). The
# count is checked too, so a plugin that silently vanishes from manifest.ttl -
# which on the device just means one fewer pedal in the browser - fails here.
PLUGINS = [
    ("http://looperlative.com/plugins/sustain",        MONO_PORTS,   EXPECTED_RANGES),
    ("http://looperlative.com/plugins/sustain_stereo", STEREO_PORTS, EXPECTED_RANGES),
]

# Symbols that must carry pprops:trigger. Both are rising-edge detected in
# run(), so without it a UI click latches the port at 1.0 and no second press
# ever produces an edge - the plugin then appears to work once and then jam.
TRIGGER_PORTS = ["capture", "fade"]

# modgui predicates whose object is a file that must exist in the bundle.
MODGUI_FILES = ["iconTemplate", "stylesheet", "screenshot", "thumbnail"]


def load_lilv():
    for name in ("liblilv-0.so.0", "liblilv-0.so", "liblilv.so"):
        try:
            return ctypes.CDLL(name)
        except OSError:
            continue
    sys.exit("could not load liblilv (apt install liblilv-0-0)")


lilv = load_lilv()

P = ctypes.c_void_p
CP = ctypes.c_char_p

_SIGS = [
    ("lilv_world_new", [], P),
    ("lilv_world_free", [P], None),
    ("lilv_world_load_bundle", [P, P], None),
    ("lilv_world_get_all_plugins", [P], P),
    ("lilv_world_find_nodes", [P, P, P, P], P),
    ("lilv_new_uri", [P, CP], P),
    ("lilv_new_file_uri", [P, CP, CP], P),
    ("lilv_node_free", [P], None),
    ("lilv_node_as_string", [P], CP),
    ("lilv_node_as_uri", [P], CP),
    ("lilv_node_as_float", [P], ctypes.c_float),
    ("lilv_node_is_uri", [P], ctypes.c_bool),
    ("lilv_plugins_get_by_uri", [P, P], P),
    ("lilv_plugins_size", [P], ctypes.c_uint),
    ("lilv_plugin_get_uri", [P], P),
    ("lilv_plugin_get_num_ports", [P], ctypes.c_uint),
    ("lilv_plugin_get_port_by_index", [P, ctypes.c_uint], P),
    ("lilv_port_get_symbol", [P, P], P),
    ("lilv_port_get_name", [P, P], P),
    ("lilv_port_is_a", [P, P, P], ctypes.c_bool),
    ("lilv_port_has_property", [P, P, P], ctypes.c_bool),
    ("lilv_port_get_range", [P, P, P, P, P], None),
    ("lilv_nodes_size", [P], ctypes.c_uint),
    ("lilv_nodes_begin", [P], P),
    ("lilv_nodes_get", [P, P], P),
    ("lilv_nodes_next", [P, P], P),
    ("lilv_nodes_is_end", [P, P], ctypes.c_bool),
    ("lilv_nodes_free", [P], None),
]

for _name, _args, _res in _SIGS:
    _fn = getattr(lilv, _name)
    _fn.argtypes = _args
    _fn.restype = _res


class Report:
    def __init__(self):
        self.failures = 0

    def check(self, ok, label, detail=""):
        if ok:
            print("  PASS  %s" % label)
        else:
            self.failures += 1
            print("  FAIL  %s%s" % (label, ("  <- " + detail) if detail else ""))
        return ok


def node_str(node):
    if not node:
        return None
    return lilv.lilv_node_as_string(node).decode()


def nodes_to_list(nodes):
    out = []
    if not nodes:
        return out
    it = lilv.lilv_nodes_begin(nodes)
    while not lilv.lilv_nodes_is_end(nodes, it):
        out.append(lilv.lilv_nodes_get(nodes, it))
        it = lilv.lilv_nodes_next(nodes, it)
    return out


def verify(bundle_path):
    bundle_path = os.path.abspath(bundle_path)
    if not os.path.isdir(bundle_path):
        sys.exit("not a directory: %s" % bundle_path)

    rep = Report()
    world = lilv.lilv_world_new()

    # lilv wants a directory URI with a trailing slash.
    uri_node = lilv.lilv_new_file_uri(world, None, (bundle_path + "/").encode())
    lilv.lilv_world_load_bundle(world, uri_node)

    plugins = lilv.lilv_world_get_all_plugins(world)
    count = lilv.lilv_plugins_size(plugins)
    rep.check(count == len(PLUGINS),
              "bundle declares exactly %d plugins" % len(PLUGINS),
              "lilv found %d" % count)

    classes = {
        "input": lilv.lilv_new_uri(world, (LV2_CORE + "InputPort").encode()),
        "output": lilv.lilv_new_uri(world, (LV2_CORE + "OutputPort").encode()),
        "control": lilv.lilv_new_uri(world, (LV2_CORE + "ControlPort").encode()),
        "audio": lilv.lilv_new_uri(world, (LV2_CORE + "AudioPort").encode()),
    }
    trigger_prop = lilv.lilv_new_uri(world, (PPROPS + "trigger").encode())

    for uri, expected_ports, expected_ranges in PLUGINS:
        print()
        print("  %s" % uri)
        verify_plugin(world, plugins, rep, classes, trigger_prop,
                      uri, expected_ports, expected_ranges)

    lilv.lilv_world_free(world)
    return rep.failures


def verify_plugin(world, plugins, rep, classes, trigger_prop,
                  plugin_uri, expected_ports, expected_ranges):
    want = lilv.lilv_new_uri(world, plugin_uri.encode())
    plugin = lilv.lilv_plugins_get_by_uri(plugins, want)
    if not rep.check(bool(plugin), "plugin URI is discoverable",
                     "lilv parsed the bundle but not this URI"):
        return

    # --- ports -------------------------------------------------------------
    n_ports = lilv.lilv_plugin_get_num_ports(plugin)
    rep.check(n_ports == len(expected_ports), "port count is %d" % len(expected_ports),
              "found %d" % n_ports)

    for index, symbol, name, direction, kind in expected_ports:
        if index >= n_ports:
            rep.check(False, "port %d (%s) exists" % (index, symbol))
            continue
        port = lilv.lilv_plugin_get_port_by_index(plugin, index)
        got_symbol = node_str(lilv.lilv_port_get_symbol(plugin, port))
        got_name = node_str(lilv.lilv_port_get_name(plugin, port))
        is_dir = lilv.lilv_port_is_a(plugin, port, classes[direction])
        is_kind = lilv.lilv_port_is_a(plugin, port, classes[kind])

        rep.check(got_symbol == symbol, "port %d symbol is '%s'" % (index, symbol),
                  "got '%s'" % got_symbol)
        rep.check(got_name == name, "port %d name is '%s'" % (index, name),
                  "got '%s'" % got_name)
        rep.check(is_dir and is_kind,
                  "port %d is a %s %s port" % (index, direction, kind))

        if symbol in expected_ranges:
            d = P()
            lo = P()
            hi = P()
            lilv.lilv_port_get_range(plugin, port,
                                     ctypes.byref(d), ctypes.byref(lo), ctypes.byref(hi))
            got = tuple(
                round(lilv.lilv_node_as_float(n), 4) if n else None for n in (d, lo, hi)
            )
            rep.check(got == expected_ranges[symbol],
                      "port %d range (default, min, max) is %s"
                      % (index, expected_ranges[symbol]),
                      "got %s" % (got,))

        if symbol in TRIGGER_PORTS:
            rep.check(lilv.lilv_port_has_property(plugin, port, trigger_prop),
                      "port %d ('%s') carries pprops:trigger" % (index, symbol),
                      "without it the UI latches the port at 1.0 and the "
                      "second press produces no rising edge")

    # --- modgui ------------------------------------------------------------
    # modgui.ttl is pulled in through the manifest's rdfs:seeAlso, so if this
    # block is missing the seeAlso is wrong even though the plugin itself loads.
    subject = lilv.lilv_plugin_get_uri(plugin)
    gui_pred = lilv.lilv_new_uri(world, (MODGUI + "gui").encode())
    guis = nodes_to_list(lilv.lilv_world_find_nodes(world, subject, gui_pred, None))

    if not rep.check(len(guis) == 1, "exactly one modgui:gui block",
                     "found %d - check rdfs:seeAlso <modgui.ttl> in manifest.ttl"
                     % len(guis)):
        return

    gui = guis[0]
    templates = {}
    for key in MODGUI_FILES + ["resourcesDirectory"]:
        pred = lilv.lilv_new_uri(world, (MODGUI + key).encode())
        vals = nodes_to_list(lilv.lilv_world_find_nodes(world, gui, pred, None))
        if not rep.check(len(vals) == 1, "modgui:%s is declared" % key,
                         "found %d values" % len(vals)):
            continue
        target = node_str(vals[0])
        # lilv resolves these to absolute file: URIs.
        path = target[7:] if target.startswith("file://") else target
        if rep.check(os.path.exists(path),
                     "modgui:%s resolves to a file in the bundle" % key,
                     "missing: %s" % path):
            templates[key] = path

    # --- the icon template's Mustache sections balance ---------------------
    for key in ("iconTemplate", "settingsTemplate"):
        if key in templates:
            bad = mustache_section_errors(templates[key])
            rep.check(not bad, "modgui:%s Mustache sections balance" % key,
                      "; ".join(bad))


# Mustache tags, with triple-stache stripped first so {{{ns}}} is not mistaken
# for a tag named "{ns".
_TRIPLE = re.compile(r"\{\{\{.*?\}\}\}", re.S)
_TAG = re.compile(r"\{\{([#^/&!>]?)\s*(.*?)\s*\}\}", re.S)


def mustache_section_errors(path):
    """Return a list of section-balance problems in a Mustache template.

    Worth a build gate because the failure is completely silent. Mustache has no
    host-side notion of a comment - it parses the entire file, HTML comments
    included - so a section tag written as prose inside an <!-- --> opens a
    section that is never closed. Mustache.render() then throws in the browser,
    mod-ui cannot build the pedal icon, and the plugin simply refuses to be
    dragged onto the pedalboard. Nothing reaches the server: no request, no log
    line, nothing in mod-host.log, and every server-side check still passes.
    """
    with open(path, encoding="utf-8", errors="replace") as fh:
        text = _TRIPLE.sub("", fh.read())

    stack = []
    errors = []
    for kind, name in _TAG.findall(text):
        if kind in ("#", "^"):
            stack.append(name)
        elif kind == "/":
            if not stack:
                errors.append("{{/%s}} closes a section that was never opened" % name)
            elif stack[-1] != name:
                errors.append("{{/%s}} closes while {{#%s}} is still open"
                              % (name, stack[-1]))
            else:
                stack.pop()
    for name in stack:
        errors.append("{{#%s}} is never closed" % name)
    return errors


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: verify-bundle.py <bundle.lv2>")
    print("Verifying %s with lilv:" % sys.argv[1])
    failures = verify(sys.argv[1])
    print()
    print()
    if failures:
        print("%d check(s) FAILED" % failures)
        return 1
    print("all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
