set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR AMD64)
set(CMAKE_CROSSCOMPILING TRUE)

set(CMAKE_C_COMPILER /usr/local/bin/clang-cl)
set(CMAKE_CXX_COMPILER /usr/local/bin/clang-cl)
set(CMAKE_LINKER /usr/bin/lld-link)
set(CMAKE_AR /usr/bin/llvm-lib)
set(CMAKE_MT /usr/bin/llvm-mt)
set(CMAKE_RC_COMPILER /usr/bin/llvm-rc)

set(_xwin_root "/opt/xwin")

set(_clang_target_flags
    "--target=x86_64-pc-windows-msvc -Wno-unused-command-line-argument -imsvc ${_xwin_root}/crt/include -imsvc ${_xwin_root}/sdk/include/ucrt -imsvc ${_xwin_root}/sdk/include/um -imsvc ${_xwin_root}/sdk/include/shared"
)
set(CMAKE_C_FLAGS_INIT "${_clang_target_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_clang_target_flags}")

set(_lld_link_flags
    "/manifest:no /libpath:\"${_xwin_root}/crt/lib/x86_64\" /libpath:\"${_xwin_root}/sdk/lib/ucrt/x86_64\" /libpath:\"${_xwin_root}/sdk/lib/um/x86_64\""
)
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_lld_link_flags}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_lld_link_flags}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_lld_link_flags}")

# Match official OBS Studio Release runtime (/MD)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL" CACHE STRING "" FORCE)

# Allow CMAKE_PREFIX_PATH SDK packages while ignoring host Linux /usr libraries & headers
set(CMAKE_FIND_ROOT_PATH "${_xwin_root}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)
set(CMAKE_SYSTEM_IGNORE_PREFIX_PATH "/usr;/lib;/usr/lib;/usr/local/lib" CACHE STRING "" FORCE)
