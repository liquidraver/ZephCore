"""Compile the functions under test out of a source that does not build on the host.

Usage: extract_functions.py <source> <output> <function name>...
"""
import sys
from pathlib import Path

from extract_sx126x_helpers import functions

if __name__ == "__main__":
    source = Path(sys.argv[1]).read_text(encoding="utf-8")
    Path(sys.argv[2]).write_text(functions(source, sys.argv[3:]), encoding="utf-8")
