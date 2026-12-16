"""Load the layout like the ASUS driver and dispatch one simulated turn."""

import os
import subprocess
import sys
from importlib import import_module

assert os.environ["XDG_SESSION_TYPE"] == "x11"
assert sys.argv[2] == os.environ["ASUS_DIALPAD_DIR"] + "/"
layout = import_module("layouts." + sys.argv[1])
assert layout.circle_diameter == 919
assert set(layout.app_shortcuts) == {"none"}
actions = layout.app_shortcuts["none"]
assert actions["center"] == [{"key": "mute"}]
turn = os.environ["TEST_TURN"]
plain, modified = actions[turn]
volume = "louder" if turn == "clockwise" else "quieter"
assert modified == {"modifier": "shift", "key": volume}
assert plain["trigger"] == "immediate" and "key" not in plain and "modifier" not in plain
subprocess.run(plain["command"], shell=True, check=True)
