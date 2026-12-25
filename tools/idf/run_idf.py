"""Run ESP-IDF's idf.py from Git Bash on Windows.

ESP-IDF refuses to start while MSYSTEM is set (it thinks it is MSYS and that
the Windows toolchain cannot be used), so clear it before running idf.py.
The IDF checkout lives in `.tools/esp-idf-v6.1` inside this project; set
IDF_PATH to override it.
"""

import os
import runpy
import sys

PROJECT_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
IDF_HOME = os.environ.get("IDF_PATH", os.path.join(PROJECT_ROOT, ".tools", "esp-idf-v6.1"))

os.environ.pop("MSYSTEM", None)
os.environ["IDF_PATH"] = IDF_HOME
# idf.py compares sys.executable (native separators) with this path; normalise it
# so the move to a project-local toolchain does not produce a spurious warning.
if os.environ.get("IDF_PYTHON_ENV_PATH"):
    os.environ["IDF_PYTHON_ENV_PATH"] = os.path.normpath(os.environ["IDF_PYTHON_ENV_PATH"])
sys.path.insert(0, os.path.join(IDF_HOME, "tools"))

IDF = os.path.join(IDF_HOME, "tools", "idf.py")
sys.argv = [IDF] + sys.argv[1:]
runpy.run_path(IDF, run_name="__main__")
