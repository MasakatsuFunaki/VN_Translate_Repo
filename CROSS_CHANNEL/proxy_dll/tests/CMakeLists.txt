# Test pyramid for CROSS_CHANNEL proxy_dll.
#
# Tiers:
#   UT/      — unit tests (one file per class/module: <subject>_ut.cpp)
#   SYSTEM/  — black-box tests of the built DLL and retail-binary hook sites
#
# Run only one tier:
#   ctest -L UT      (in build dir)
#   ctest -L SYSTEM

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/UT/CMakeLists.txt")
    add_subdirectory(UT)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/SYSTEM/CMakeLists.txt")
    add_subdirectory(SYSTEM)
endif()
