# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later
# 3.25: CMakePresets.json is schema version 6, which 3.25 introduced.
cmake_minimum_required(VERSION 3.25)
project(tidystick VERSION 1.2.10 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()
# The author's own build tooling, where the file is there: it is no part of the public source and nothing needs it. It
# may set TIDYSTICK_TEST_LAUNCHER, what starts the tests whose command is a script, and the packages' maintainer.
include(cmake/OwnTooling.cmake OPTIONAL RESULT_VARIABLE tidystick_own_tooling)
include(CTest)
include(GNUInstallDirs)
# Where the package installs (cmake/Packaging.cmake), whatever CMAKE_INSTALL_PREFIX a build has.
set(TIDYSTICK_PACKAGE_PREFIX /usr)
# A struct initialized by its members' names may leave the others at their defaults.
set(tidystick_warnings -Wall -Wextra -Wpedantic -Wswitch-enum -Wno-missing-field-initializers)
find_package(Qt6 6.8 REQUIRED COMPONENTS Core DBus Widgets LinguistTools Multimedia)
# Audio tags: TagLib 2.0 is the floor (Debian 13); the tag readers of the 1.x releases crashed on damaged files.
find_package(PkgConfig REQUIRED)
pkg_check_modules(TAGLIB REQUIRED IMPORTED_TARGET taglib>=2.0)
if(BUILD_TESTING)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Test)
endif()

add_library(tidystick_core STATIC
    core/audio_conversion.cpp core/audio_conversion.h
    core/audio_tags.cpp core/audio_tags.h
    core/boot_files.cpp core/boot_files.h
    core/copy_folders.cpp core/copy_folders.h
    core/drive_contents.cpp core/drive_contents.h
    core/drive_lock.cpp core/drive_lock.h
    core/drive_report.cpp core/drive_report.h
    core/drive_names.cpp core/drive_names.h
    core/error.cpp core/error.h
    core/leftover_copy.cpp core/leftover_copy.h
    core/locale_setting.cpp core/locale_setting.h
    core/name_order.cpp core/name_order.h
    core/open_file.h core/pull_safe.cpp core/pull_safe.h
    core/plan_room.cpp core/plan_room.h
    core/set_order.cpp core/set_order.h
    core/sort_folder.cpp core/sort_folder.h
    core/write_drive.cpp core/write_drive.h)
target_include_directories(tidystick_core PUBLIC core)
target_link_libraries(tidystick_core PUBLIC Qt6::Core PRIVATE PkgConfig::TAGLIB)
add_executable(tidystick-sort app/tidystick_sort.cpp)
target_link_libraries(tidystick-sort PRIVATE tidystick_core)
foreach(target tidystick_core tidystick-sort)
    target_compile_options(${target} PRIVATE ${tidystick_warnings})
endforeach()

# The drives library: tidystick_drives, its header drives/drive.h.
add_library(tidystick_drives STATIC
    drives/drives.cpp drives/drive.h
    drives/find_drives.cpp drives/find_drives.h
    drives/preparation.cpp drives/preparation.h)
set_target_properties(tidystick_drives PROPERTIES AUTOMOC ON)
target_include_directories(tidystick_drives PUBLIC drives)
target_link_libraries(tidystick_drives PUBLIC Qt6::Core Qt6::DBus)
target_compile_options(tidystick_drives PRIVATE ${tidystick_warnings})
if(BUILD_TESTING)
    foreach(test drives_test drives_on_images_test)
        add_executable(${test} tests/${test}.cpp)
        set_target_properties(${test} PROPERTIES AUTOMOC ON)
        target_link_libraries(${test} PRIVATE tidystick_drives Qt6::Test)
        target_compile_options(${test} PRIVATE ${tidystick_warnings})
        add_test(NAME ${test} COMMAND ${test})
    endforeach()
    # drives_on_images_test takes the loop devices away through tests/images.py, so it needs the folder.
    target_compile_definitions(drives_on_images_test PRIVATE TIDYSTICK_TESTS="${PROJECT_SOURCE_DIR}/tests")
    # A fake that asks no drive of the computer's own for its free space.
    target_link_options(drives_on_images_test PRIVATE -Wl,--wrap=statvfs)
    set_tests_properties(drives_on_images_test PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 120)
endif()

# The window: a library, so that its tests drive it without the program.
add_library(tidystick_app STATIC
    app/about_dialog.cpp app/about_dialog.h
    app/action_icons.cpp app/action_icons.h
    app/app_icon.cpp app/app_icon.h
    app/arrangement.cpp app/arrangement.h
    app/audio_preview.cpp app/audio_preview.h
    app/background.cpp app/background.h
    app/conversion_settings.cpp app/conversion_settings.h
    app/drive_model.cpp app/drive_model.h
    app/drive_info.cpp app/drive_info.h
    app/drive_texts.cpp app/drive_texts.h
    app/drive_view.cpp app/drive_view.h
    app/held_files.cpp app/held_files.h
    app/incoming.cpp app/incoming.h
    app/info_dialog.cpp app/info_dialog.h
    app/label_edit.cpp app/label_edit.h
    app/main_window.cpp app/main_window.h
    app/prepare_dialog.cpp app/prepare_dialog.h
    app/preview_file.cpp app/preview_file.h
    app/rename_drive_dialog.cpp app/rename_drive_dialog.h
    app/translations.cpp app/translations.h
    app/user_manual.cpp app/user_manual.h)
target_include_directories(tidystick_app PUBLIC app)
# For the generated app_icon_sizes.h and languages.h.
target_include_directories(tidystick_app PRIVATE ${PROJECT_BINARY_DIR})
# Qt6::Multimedia: the audio previews (app/audio_preview.cpp), QMediaPlayer with a QAudioOutput.
target_link_libraries(tidystick_app PUBLIC tidystick_core tidystick_drives Qt6::Widgets Qt6::Multimedia)
add_executable(tidystick app/main.cpp)
target_link_libraries(tidystick PRIVATE tidystick_app)
target_compile_definitions(tidystick PRIVATE TIDYSTICK_VERSION="${PROJECT_VERSION}")
foreach(target tidystick_app tidystick)
    set_target_properties(${target} PROPERTIES AUTOMOC ON)
    target_compile_options(${target} PRIVATE ${tidystick_warnings})
endforeach()
# The languages of the program's texts (i18n/languages.txt, the one list of them), for the program in the header made here.
set(tidystick_languages_file ${PROJECT_SOURCE_DIR}/i18n/languages.txt)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${tidystick_languages_file})
file(STRINGS ${tidystick_languages_file} tidystick_languages REGEX "^[a-z]+$")
list(TRANSFORM tidystick_languages REPLACE "(.+)" "\"\\1\"" OUTPUT_VARIABLE tidystick_languages_list)
list(JOIN tidystick_languages_list ", " tidystick_languages_list)
configure_file(cmake/languages.h.in ${PROJECT_BINARY_DIR}/languages.h @ONLY)
# English holds only the plural forms. The texts of every target are in one file a language: `tidystick_lupdate` takes
# them from the sources.
set(tidystick_texts)
set(tidystick_lupdate_commands)
foreach(language ${tidystick_languages})
    set(text_file ${PROJECT_SOURCE_DIR}/i18n/tidystick_${language}.ts)
    list(APPEND tidystick_texts ${text_file})
    set(plural_only)
    if(language STREQUAL "en")
        set(plural_only -pluralonly)
    endif()
    list(APPEND tidystick_lupdate_commands
        COMMAND Qt6::lupdate -locations none -no-obsolete ${plural_only} core app -ts ${text_file})
endforeach()
set_source_files_properties(${tidystick_texts} PROPERTIES OUTPUT_LOCATION ${PROJECT_BINARY_DIR}/i18n)
qt_add_translation(tidystick_qm ${tidystick_texts})
add_custom_target(tidystick_lupdate ${tidystick_lupdate_commands}
    WORKING_DIRECTORY ${PROJECT_SOURCE_DIR} VERBATIM)
qt_add_resources(tidystick_app texts PREFIX / BASE ${PROJECT_BINARY_DIR} FILES ${tidystick_qm})
qt_add_resources(tidystick_app licence PREFIX /tidystick BASE ${PROJECT_SOURCE_DIR} FILES LICENSE)
# The version history Help > About shows, in the window's language; the packages' release notes come from the same files.
list(TRANSFORM tidystick_languages REPLACE "(.+)" "history/\\1.html" OUTPUT_VARIABLE tidystick_histories)
qt_add_resources(tidystick_app history PREFIX /tidystick BASE ${PROJECT_SOURCE_DIR} FILES ${tidystick_histories})
# The icon, drawn by tools/icon_pngs.py. The window's icon goes to the X server in one request, so the largest stays out.
set(tidystick_icon_sizes 16 22 24 32 48 64 128 256)
# The app reads the sizes from the header generated here, so this list is the one source for what the resources
# bundle and the packages install.
list(JOIN tidystick_icon_sizes ", " tidystick_icon_sizes_list)
configure_file(cmake/app_icon_sizes.h.in ${PROJECT_BINARY_DIR}/app_icon_sizes.h @ONLY)
list(TRANSFORM tidystick_icon_sizes REPLACE "(.+)" "app/icons/png/tidystick-\\1.png" OUTPUT_VARIABLE tidystick_icons)
qt_add_resources(tidystick_app icons PREFIX /tidystick BASE ${PROJECT_SOURCE_DIR} FILES ${tidystick_icons})

# tidystick-sort is a test driver, not shipped.
install(TARGETS tidystick)
set(tidystick_hicolor ${CMAKE_INSTALL_DATADIR}/icons/hicolor)
foreach(size ${tidystick_icon_sizes} 512)
    install(FILES app/icons/png/tidystick-${size}.png DESTINATION ${tidystick_hicolor}/${size}x${size}/apps RENAME tidystick.png)
endforeach()
install(FILES app/icons/tidystick.svg DESTINATION ${tidystick_hicolor}/scalable/apps)
include(cmake/Packaging.cmake)

if(BUILD_TESTING)
    # The Qt Test programs of core and app.
    set(tidystick_qt_tests audio_conversion_test audio_tags_test arrangement_test error_test
        label_tools_test translations_test window_test write_drive_test)
    foreach(test ${tidystick_qt_tests})
        add_executable(${test} tests/${test}.cpp)
        set_target_properties(${test} PROPERTIES AUTOMOC ON)
        target_link_libraries(${test} PRIVATE tidystick_app Qt6::Test)
        target_compile_definitions(${test} PRIVATE TIDYSTICK_TESTS="${PROJECT_SOURCE_DIR}/tests")
        target_compile_options(${test} PRIVATE ${tidystick_warnings})
        # write_drive_test is none by itself: write_on_images.py runs it, and window_test's image_ functions, on images.
        if(NOT test STREQUAL write_drive_test)
            add_test(NAME ${test} COMMAND ${test})
            set_tests_properties(${test} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
        else()
            # Fakes that record the flushes and changes of the drive, to check which came first, and kill the write
            # before a counted change, or let one fail; one of pread and rmdir that fail; one of close, for a file that was
            # written; one of statvfs, for a computer with little free space or a drive that turned read-only; and one of
            # read_sound_length, to stop the write while it runs.
            target_link_options(${test} PRIVATE
                -Wl,--wrap=fsync,--wrap=syncfs,--wrap=renameat2,--wrap=unlink,--wrap=rmdir,--wrap=mkdir,--wrap=pread,--wrap=close,--wrap=statvfs,--wrap=statx,--wrap=_ZN9tidystick17read_sound_lengthERKNSt10filesystem7__cxx114pathERKSt10stop_token)
        endif()
    endforeach()
    # A fake of lstat, to answer as a damaged drive does (tests/lstat_answer.h).
    foreach(test window_test write_drive_test)
        target_sources(${test} PRIVATE tests/lstat_answer.h tests/reading_gate.h)
        target_link_options(${test} PRIVATE -Wl,--wrap=lstat)
    endforeach()
    foreach(test audio_conversion_test audio_tags_test write_drive_test)
        target_sources(${test} PRIVATE tests/file_size_limit.h)
    endforeach()
    # Gates before the reading of titles and of the preview's file, to answer as slowly as a failing drive does.
    target_sources(window_test PRIVATE tests/audio_tags_gate.h tests/preview_read_gate.h)
    # And a flush of the drive that fails.
    target_link_options(window_test PRIVATE
        -Wl,--wrap=syncfs,--wrap=pread,--wrap=_ZN9tidystick15read_audio_tagsERKNSt10filesystem7__cxx114pathE)
    # They read the converted files' pictures back by TagLib.
    target_link_libraries(audio_conversion_test PRIVATE PkgConfig::TAGLIB)
    target_link_libraries(audio_tags_test PRIVATE PkgConfig::TAGLIB)
    # A read error for ffmpeg, loaded into it, without a sanitizer build's runtime, which ffmpeg does not have; and, built
    # in, for the test's own process.
    add_library(read_error MODULE tests/read_error.cpp)
    target_compile_options(read_error PRIVATE ${tidystick_warnings} -fno-sanitize=all)
    target_link_options(read_error PRIVATE -fno-sanitize=all)
    target_link_libraries(read_error PRIVATE ${CMAKE_DL_LIBS})
    add_dependencies(audio_conversion_test read_error)
    target_sources(audio_conversion_test PRIVATE tests/read_error.cpp)
    target_link_libraries(audio_conversion_test PRIVATE ${CMAKE_DL_LIBS})
    target_compile_definitions(audio_conversion_test PRIVATE TIDYSTICK_READ_ERROR="$<TARGET_FILE:read_error>")
    # Without ffmpeg it exits 77: a skip, which is no pass.
    set_tests_properties(audio_conversion_test PROPERTIES SKIP_RETURN_CODE 77)
    # A skip (the tools of label_tools_test missing) is no pass.
    set_tests_properties(label_tools_test PROPERTIES SKIP_RETURN_CODE 77)
    target_compile_definitions(translations_test PRIVATE TIDYSTICK_LUPDATE="$<TARGET_FILE:Qt6::lupdate>")
    target_sources(translations_test PRIVATE tests/fake_drives.h)
    target_sources(window_test PRIVATE tests/fake_drives.h)
    # The tests read the bundled icon sizes and the languages from the same generated headers the app uses.
    target_include_directories(window_test PRIVATE ${PROJECT_BINARY_DIR})
    target_include_directories(translations_test PRIVATE ${PROJECT_BINARY_DIR})
    # No test: the window to look at, on folders or a loop device (its header says how).
    add_executable(window_demo tests/window_demo.cpp tests/fake_drives.h)
    set_target_properties(window_demo PROPERTIES AUTOMOC ON)
    target_link_libraries(window_demo PRIVATE tidystick_app)
    target_compile_options(window_demo PRIVATE ${tidystick_warnings})
    # No test by itself: the one session of the window that privacy_check.py runs without a network, in a home of its
    # own, and judges (the manual's Privacy section).
    add_executable(privacy_session tests/privacy_session.cpp tests/fake_drives.h)
    set_target_properties(privacy_session PROPERTIES AUTOMOC ON)
    target_link_libraries(privacy_session PRIVATE tidystick_app Qt6::Test)
    target_compile_definitions(privacy_session PRIVATE TIDYSTICK_TESTS="${PROJECT_SOURCE_DIR}/tests")
    target_compile_options(privacy_session PRIVATE ${tidystick_warnings})
    add_test(NAME privacy_check COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/privacy_check.py $<TARGET_FILE:privacy_session>)
    set_tests_properties(privacy_check PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 120)
    # Sources only, no build needed: no network code, no log file, no setting beyond the manual's (its Privacy section).
    add_test(NAME privacy_sources COMMAND python3 ${PROJECT_SOURCE_DIR}/tests/privacy_sources_check.py)
    # Sources only: Arch's install script of the repository on scratch copies of pacman.conf, edited ones too.
    add_test(NAME arch_install_check COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/arch_install_check.py)
    # Sources only: how the image tests' script judges skips and failures and detaches its images.
    add_test(NAME write_on_images_check COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/write_on_images_check.py)
    # Sources only: the release notes taken from the version history into the packages (tools/release_notes.py).
    add_test(NAME release_notes_check COMMAND python3 -I ${PROJECT_SOURCE_DIR}/tests/release_notes_check.py)
    add_test(NAME write_on_images COMMAND ${TIDYSTICK_TEST_LAUNCHER} python3 ${PROJECT_SOURCE_DIR}/tests/write_on_images.py
        $<TARGET_FILE:write_drive_test> $<TARGET_FILE:window_test>)
    add_test(NAME sort_on_images COMMAND ${TIDYSTICK_TEST_LAUNCHER} python3 ${PROJECT_SOURCE_DIR}/tests/sort_on_images.py
        $<TARGET_FILE:tidystick-sort>)
    set_tests_properties(sort_on_images write_on_images PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 120)
    # The longest test on images; a loaded machine takes twice its time on an idle one. Its images run at the same
    # time, mostly waiting for them.
    set_tests_properties(write_on_images PROPERTIES TIMEOUT 300 PROCESSORS 3)
endif()
if(tidystick_own_tooling)
    tidystick_own_checks()
endif()
