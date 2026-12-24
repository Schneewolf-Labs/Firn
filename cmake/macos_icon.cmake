# Generates a macOS .icns app icon from a square PNG using built-in macOS
# tools (sips + python3). Packing the PNG-based icns chunks directly avoids
# iconutil's CoreServices/IconServices sandbox and headless-CI quirks while
# producing a standard multi-resolution .icns bundle icon.
#
# Invoked by app/CMakeLists.txt at build time:
#   cmake -DINPUT=assets/icon.png -DOUTPUT=build/app/Firn.icns -P cmake/macos_icon.cmake

if(NOT INPUT OR NOT OUTPUT)
  message(FATAL_ERROR "macos_icon.cmake requires -DINPUT=... and -DOUTPUT=...")
endif()

find_program(SIPS_EXE sips REQUIRED)
find_program(PYTHON3_EXE python3 REQUIRED)

get_filename_component(output_dir "${OUTPUT}" DIRECTORY)
get_filename_component(output_stem "${OUTPUT}" NAME_WE)
set(work_dir "${output_dir}/${output_stem}.icns.tmp")

file(REMOVE_RECURSE "${work_dir}")
file(MAKE_DIRECTORY "${work_dir}")

foreach(px 16 32 64 128 256 512 1024)
  execute_process(
    COMMAND "${SIPS_EXE}" -s format png -z "${px}" "${px}" "${INPUT}"
            --out "${work_dir}/${px}.png"
    RESULT_VARIABLE sips_res
    OUTPUT_QUIET
    ERROR_VARIABLE sips_err
  )
  if(NOT sips_res EQUAL 0)
    file(REMOVE_RECURSE "${work_dir}")
    message(FATAL_ERROR "sips failed for ${px}px: ${sips_err}")
  endif()
endforeach()

set(pack_script "
import os, struct, sys
work_dir, output = sys.argv[1], sys.argv[2]
entries = [
    (b'icp4', 16),   # 16x16
    (b'ic11', 32),   # 16x16@2x
    (b'icp5', 32),   # 32x32
    (b'ic12', 64),   # 32x32@2x
    (b'ic07', 128),  # 128x128
    (b'ic13', 256),  # 128x128@2x
    (b'ic08', 256),  # 256x256
    (b'ic14', 512),  # 256x256@2x
    (b'ic09', 512),  # 512x512
    (b'ic10', 1024), # 512x512@2x
]
cache = {}
chunks = []
for ostype, px in entries:
    if px not in cache:
        with open(os.path.join(work_dir, f'{px}.png'), 'rb') as f:
            cache[px] = f.read()
    data = cache[px]
    chunks.append(ostype + struct.pack('>I', len(data) + 8) + data)
body = b''.join(chunks)
with open(output, 'wb') as f:
    f.write(b'icns' + struct.pack('>I', len(body) + 8) + body)
")

execute_process(
  COMMAND "${PYTHON3_EXE}" -c "${pack_script}" "${work_dir}" "${OUTPUT}"
  RESULT_VARIABLE pack_res
  ERROR_VARIABLE pack_err
)
file(REMOVE_RECURSE "${work_dir}")
if(NOT pack_res EQUAL 0)
  message(FATAL_ERROR "icns packing failed: ${pack_err}")
endif()
