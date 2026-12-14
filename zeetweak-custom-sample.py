# Save this file as zeetweak-custom.py in the same folder as zeetweak.py and customize the examples:

# Set custom defaults for command line options (see zeetweak.py --help):
DEFAULTS = {
    "width": 2200,
    "color1": "#ffcc00",
    "meas": "freq,amp,rms",
}


# Override a function - example is write_scope_image():

# 1. Save the stock function in configure() so your replacement can call it:
_original_write_scope_image = None
def configure(zt):
    global _original_write_scope_image
    _original_write_scope_image = zt.write_scope_image

# 2. Define a replacement with the same name and arguments. Change what you need, then call the stock function:
def write_scope_image(buf, state, args, filename, title_text, disp, config=None, layers=None, window=None):
    if title_text is None:
        title_text = "My Scope"
    return _original_write_scope_image( buf, state, args, filename, title_text, disp, config=config, layers=layers, window=window)

# 3. Add the function name to OVERRIDES:
OVERRIDES = {
    "write_scope_image": write_scope_image,
}
