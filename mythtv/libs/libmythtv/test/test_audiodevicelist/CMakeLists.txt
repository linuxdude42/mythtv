#
# Copyright (C) 2026 David Hampton
#
# See the file LICENSE_FSF for licensing information.
#

add_executable(test_audiodevicelist test_audiodevicelist.cpp test_audiodevicelist.h)

target_include_directories(test_audiodevicelist PRIVATE . ../..)

target_link_libraries(test_audiodevicelist PUBLIC mythtv Qt${QT_VERSION_MAJOR}::Test)

add_test(NAME AudioDeviceList COMMAND test_audiodevicelist)
