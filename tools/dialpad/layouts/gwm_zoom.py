"""ASUS DialPad layout for a GWM X11 session."""

import os
import shlex
from importlib import import_module

model = import_module("layouts." + os.environ["GWM_DIALPAD_MODEL"])
gwm = shlex.quote(os.environ["GWM_BIN"])


def __getattr__(name):
    # Use the original model's dimensions and activation area.
    return getattr(model, name)


# Use one mapping in every application. Keep the model's center button and
# modified turns (e.g. Shift for volume), replacing plain scroll with zoom.
defaults = model.app_shortcuts["none"]
app_shortcuts = {"none": {"center": defaults.get("center", [])}}
for turn, option in (("clockwise", "--zoom-in"), ("counterclockwise", "--zoom-out")):
    app_shortcuts["none"][turn] = [
        {"command": f"{gwm} {option}", "trigger": "immediate", "title": "Zoom"},
        *(entry for entry in defaults.get(turn, []) if entry.get("modifier")),
    ]
