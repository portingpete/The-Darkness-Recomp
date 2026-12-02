"""Build a child library, restore older source timestamps, and check behavior."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
CMAKE = str(ROOT / '.venv/bin/cmake') if (ROOT / '.venv/bin/cmake').is_file() else shutil.which('cmake')


@unittest.skipUnless(CMAKE and shutil.which('c++'), 'CMake and a C++ compiler are required')
class NativeCompilationStampTests(unittest.TestCase):
    def test_child_library_recompiles_changed_content_with_older_timestamp(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for directory in ('tools', 'cmake', 'renderer/child/vendor'):
                (root / directory).mkdir(parents=True)
            for name in ('tools/update_native_stamp.py', 'cmake/NativeCompilationStamp.cmake'):
                shutil.copy2(ROOT / name, root / name)
            (root / 'CMakeLists.txt').write_text('''cmake_minimum_required(VERSION 3.24)
project(StampFixture LANGUAGES C CXX)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_subdirectory(renderer/child)
add_executable(NativeProbe main.cpp)
target_link_libraries(NativeProbe PRIVATE Child NativeVendor)
include(cmake/NativeCompilationStamp.cmake)
dark_enable_native_compilation_stamp()
''')
            (root / 'renderer/child/CMakeLists.txt').write_text('''add_library(Child STATIC child.cpp child.c)
add_subdirectory(vendor)
''')
            (root / 'renderer/child/vendor/CMakeLists.txt').write_text('''project(Vendor LANGUAGES CXX)
add_library(NativeVendor STATIC vendor.cpp)
''')
            (root / 'renderer/child/vendor/vendor.cpp').write_text('int vendorValue(){return 1;}\n')
            (root / 'main.cpp').write_text('''#include <cstdio>
int childValue();extern "C" int childC();int vendorValue();
int main(){std::printf("%d\\n",childValue()+childC()+vendorValue());}
''')
            source = root / 'renderer/child/child.cpp'
            source.write_text('int childValue(){return 7;}\n')
            (root / 'renderer/child/child.c').write_text('int childC(void){return 5;}\n')
            build = root / 'build'

            def run(*arguments):
                return subprocess.run(arguments, check=True, capture_output=True, text=True).stdout.strip()

            run(CMAKE, '-S', str(root), '-B', str(build), '-G', 'Unix Makefiles',
                '-DPython3_EXECUTABLE=' + sys.executable)
            run(CMAKE, '--build', str(build), '--target', 'NativeProbe', '--parallel', '2')
            self.assertEqual(run(str(build / 'NativeProbe')), '13')
            vendor_object = next(build.rglob('vendor.cpp.o'))
            vendor_before = vendor_object.stat().st_mtime_ns
            child_c_object = next(build.rglob('child.c.o'))
            child_c_before = child_c_object.stat().st_mtime_ns
            # Also work with make/filesystems that compare whole seconds.
            time.sleep(1.05)
            source.write_text('int childValue(){return 11;}\n')
            os.utime(source, (1, 1))
            run(CMAKE, '--build', str(build), '--target', 'NativeProbe', '--parallel', '2')
            self.assertEqual(run(str(build / 'NativeProbe')), '17',
                             'Changed child code must execute despite its older restored timestamp')
            self.assertGreater(child_c_object.stat().st_mtime_ns, child_c_before,
                               'The native stamp must cover C as well as C++ compilation')
            self.assertEqual(vendor_object.stat().st_mtime_ns, vendor_before,
                             'An unrelated nested third-party project must remain cached')


if __name__ == '__main__':
    unittest.main()
