import os
import runpy
import sys

PROJECT_ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
idf_home = os.environ.get("IDF_PATH", os.path.join(PROJECT_ROOT, ".tools", "esp-idf-v6.1"))

os.environ.pop("MSYSTEM", None)
IDF = os.path.join(idf_home, "tools", "idf_tools.py")
sys.path.insert(0, os.path.join(idf_home, "tools"))
sys.argv = [IDF] + sys.argv[1:]
runpy.run_path(IDF, run_name="__main__")
