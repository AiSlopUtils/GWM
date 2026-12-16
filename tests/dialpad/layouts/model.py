"""Fixture for an ASUS driver model layout."""

circle_diameter = 919
app_shortcuts = {
    "firefox": {},
    "none": {
        "center": [{"key": "mute"}],
        "clockwise": [{"key": "scroll_up"}, {"modifier": "shift", "key": "louder"}],
        "counterclockwise": [{"key": "scroll_down"}, {"modifier": "shift", "key": "quieter"}],
    },
}
