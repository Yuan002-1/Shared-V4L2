"""Extract an unchanged production C function for the userspace harnesses."""

import re


def function(source, name):
    match = re.search(rf"^static [^\n]*\b{re.escape(name)}\([^;]*?\)\n\{{.*?^\}}",
                      source, re.MULTILINE | re.DOTALL)
    if not match:
        raise AssertionError(f"Production function not found: {name}")
    return match.group()
