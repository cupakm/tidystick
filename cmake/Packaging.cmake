# SPDX-FileCopyrightText: 2026 Marek Cupak
# SPDX-License-Identifier: GPL-3.0-or-later

# What every install puts out beyond the programs and the icon (desktop file, AppStream metainfo, man page, licence), and
# with `-DTIDYSTICK_PACKAGE=ON` the package: `cpack` in that build directory writes a .deb (TIDYSTICK_PACKAGE_FORMAT
# DEB, the default: Debian, Ubuntu) or an .rpm (RPM: Fedora), and for ARCH `makepkg` in its folder
# `packaging` packs the install tree. A package is built on the distribution release it is for, against its Qt
# (tools/release_packages.py). The commands are in docs/packaging.md.

include(GNUInstallDirs)

option(TIDYSTICK_PACKAGE "Configure the package build (cpack)" OFF)
set(TIDYSTICK_PACKAGE_FORMAT DEB CACHE STRING "The package built: DEB, RPM or ARCH")
set_property(CACHE TIDYSTICK_PACKAGE_FORMAT PROPERTY STRINGS DEB RPM ARCH)
if(NOT TIDYSTICK_PACKAGE_FORMAT MATCHES "^(DEB|RPM|ARCH)$")
    message(FATAL_ERROR "TIDYSTICK_PACKAGE_FORMAT is DEB, RPM or ARCH, not ${TIDYSTICK_PACKAGE_FORMAT}")
endif()
# The package's own release after the version (Debian revision, RPM release, Arch's pkgrel: a number there).
set(TIDYSTICK_PACKAGE_RELEASE 1 CACHE STRING "The package release after the version")
if(NOT TIDYSTICK_PACKAGE_RELEASE MATCHES "^[0-9][0-9A-Za-z.+~]*$")
    message(FATAL_ERROR "TIDYSTICK_PACKAGE_RELEASE starts with a digit and holds only letters, digits and .+~, "
        "not ${TIDYSTICK_PACKAGE_RELEASE}")
endif()
# Whoever builds a package to pass on names himself here (-DTIDYSTICK_MAINTAINER="Name <address>").
if(NOT TIDYSTICK_MAINTAINER)
    set(TIDYSTICK_MAINTAINER "Local build <nobody@example.org>")
endif()
# The project's page, in the metainfo, the packages' URL tag and the PKGBUILD's url=.
set(TIDYSTICK_HOMEPAGE_URL "https://tidystick.marekcupak.com")
# The source of the release, the archive GitHub makes of its tag, as the GPL asks for a passed-on package.
set(TIDYSTICK_SOURCE_URL "https://github.com/cupakm/tidystick/archive/refs/tags/v${PROJECT_VERSION}.tar.gz")
# TIDYSTICK_PACKAGE_PREFIX is set in CMakeLists.txt, before this file.
set(TIDYSTICK_PACKAGING_OUT "${PROJECT_BINARY_DIR}/packaging")
# The dates are the build's; SOURCE_DATE_EPOCH, when set, fixes them, so a build can be repeated byte for byte.
string(TIMESTAMP TIDYSTICK_RELEASE_DATE "%Y-%m-%d" UTC)
string(TIMESTAMP TIDYSTICK_PACKAGE_DATE "%a, %d %b %Y %H:%M:%S +0000" UTC)
string(TIMESTAMP TIDYSTICK_RPM_DATE "%a %b %d %Y" UTC)
find_program(TIDYSTICK_GZIP gzip REQUIRED)
# The release notes from the version history, history/ (tools/release_notes.py): the metainfo's release description in
# every language and the Debian and RPM changelogs' entries. A version without its entry there stops the configure, so
# no package goes out without its notes; a package build also stops when the history dates the version other than the
# release date. A change to the history configures again.
find_program(TIDYSTICK_PYTHON python3 REQUIRED)
# A trial package of a commit that is not released (tools/release_packages.py --trial) leaves that one date check out.
option(TIDYSTICK_TRIAL_BUILD "A package to try, never to release: the history may date the version otherwise" OFF)
set(tidystick_notes_date "")
if(TIDYSTICK_PACKAGE AND NOT TIDYSTICK_TRIAL_BUILD)
    set(tidystick_notes_date --date ${TIDYSTICK_RELEASE_DATE})
endif()
foreach(format metainfo deb rpm)
    string(TOUPPER ${format} upper)
    execute_process(COMMAND ${TIDYSTICK_PYTHON} -I ${PROJECT_SOURCE_DIR}/tools/release_notes.py ${PROJECT_VERSION} ${format}
            ${tidystick_notes_date}
        OUTPUT_VARIABLE TIDYSTICK_NOTES_${upper} OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
endforeach()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS history/en.html history/de.html history/sk.html
    tools/release_notes.py)

install(FILES packaging/tidystick.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
# What software centres show (summary, licence, description in three languages) comes from AppStream, not from the package.
# The file is named by the component id.
configure_file(packaging/tidystick.metainfo.xml.in "${TIDYSTICK_PACKAGING_OUT}/com.marekcupak.tidystick.metainfo.xml" @ONLY)
install(FILES "${TIDYSTICK_PACKAGING_OUT}/com.marekcupak.tidystick.metainfo.xml" DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
# Compressed as Debian policy asks, -n so that the file does not carry its date.
configure_file(packaging/tidystick.1 "${TIDYSTICK_PACKAGING_OUT}/tidystick.1" @ONLY)
execute_process(COMMAND ${TIDYSTICK_GZIP} -9n -c "${TIDYSTICK_PACKAGING_OUT}/tidystick.1"
    OUTPUT_FILE "${TIDYSTICK_PACKAGING_OUT}/tidystick.1.gz" COMMAND_ERROR_IS_FATAL ANY)
install(FILES "${TIDYSTICK_PACKAGING_OUT}/tidystick.1.gz" DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)

if(TIDYSTICK_PACKAGE AND TIDYSTICK_PACKAGE_FORMAT STREQUAL "DEB")
    # Debian's own copy of the GPL, as policy asks, and its changelog, compressed.
    set(TIDYSTICK_CC0_TEXT_NOTE " The full text of the CC0 1.0 Universal dedication is in\n /usr/share/common-licenses/CC0-1.0 on Debian systems.")
    set(TIDYSTICK_GPL_TEXT_NOTE " On Debian systems, the full text of the GNU General Public License version 3\n can be found in the file /usr/share/common-licenses/GPL-3.")
    configure_file(packaging/changelog.in "${TIDYSTICK_PACKAGING_OUT}/changelog" @ONLY)
    execute_process(COMMAND ${TIDYSTICK_GZIP} -9n -c "${TIDYSTICK_PACKAGING_OUT}/changelog"
        OUTPUT_FILE "${TIDYSTICK_PACKAGING_OUT}/changelog.Debian.gz" COMMAND_ERROR_IS_FATAL ANY)
    install(FILES "${TIDYSTICK_PACKAGING_OUT}/changelog.Debian.gz" DESTINATION ${CMAKE_INSTALL_DOCDIR})
    # Lintian asks for a closed bug only for a package's first revision by that name.
    if(TIDYSTICK_PACKAGE_RELEASE STREQUAL "1")
        string(CONCAT TIDYSTICK_LINTIAN_FIRST_REVISION
            "# The package does not go into the Debian archive, so there is no ITP bug for its first entry to close.\n"
            "tidystick: initial-upload-closes-no-bugs")
    else()
        set(TIDYSTICK_LINTIAN_FIRST_REVISION "")
    endif()
    configure_file(packaging/lintian-overrides.in "${TIDYSTICK_PACKAGING_OUT}/lintian-overrides" @ONLY)
    install(FILES "${TIDYSTICK_PACKAGING_OUT}/lintian-overrides" DESTINATION ${CMAKE_INSTALL_DATADIR}/lintian/overrides
        RENAME tidystick)
else()
    # Where an RPM, a bundle or a plain install keeps the licence text.
    set(TIDYSTICK_GPL_TEXT_NOTE " Full text: ${CMAKE_INSTALL_DATADIR}/licenses/tidystick/GPL-3.0-or-later.txt below the\n installation prefix.")
    install(FILES LICENSES/GPL-3.0-or-later.txt DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/tidystick)
    set(TIDYSTICK_CC0_TEXT_NOTE " The full text of the CC0 1.0 Universal dedication is at\n https://creativecommons.org/publicdomain/zero/1.0/legalcode")
endif()
configure_file(packaging/copyright.in "${TIDYSTICK_PACKAGING_OUT}/copyright" @ONLY)
install(FILES "${TIDYSTICK_PACKAGING_OUT}/copyright" DESTINATION ${CMAKE_INSTALL_DOCDIR})

if(NOT TIDYSTICK_PACKAGE)
    return()
endif()

# The signed Tidystick repository, added by the package itself as package files, so that the system's own updates bring
# Tidystick's (docs/packaging.md, Repositories): the key that signs it (packaging/sources/tidystick.asc, the public key
# of packaging/repository/repository.toml's fingerprint) and the family's source naming it. Nothing runs by itself; removing
# the package removes the source. The address, fingerprint and suites are that file's, by
# which the repository is published.
execute_process(COMMAND ${TIDYSTICK_PYTHON} -I ${PROJECT_SOURCE_DIR}/tools/repository_values.py
    ${PROJECT_SOURCE_DIR}/packaging/repository/repository.toml
    OUTPUT_VARIABLE tidystick_repository_values OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
string(REPLACE "\n" ";" tidystick_repository_values "${tidystick_repository_values}")
foreach(line ${tidystick_repository_values})
    string(REGEX MATCH "^([A-Z_]+)=(.*)$" matched "${line}")
    set(TIDYSTICK_REPOSITORY_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
endforeach()
string(REPLACE "," ";" TIDYSTICK_REPOSITORY_SUITES_DEB "${TIDYSTICK_REPOSITORY_SUITES_DEB}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS packaging/repository/repository.toml tools/repository_values.py)
set(TIDYSTICK_REPOSITORY_KEY "${PROJECT_SOURCE_DIR}/packaging/sources/tidystick.asc")
# The tidystick-repository package of 1.2.3 and before added the repository by itself; the package takes its place.
set(TIDYSTICK_REPOSITORY_SETUP_PACKAGE tidystick-repository)

if(TIDYSTICK_PACKAGE_FORMAT STREQUAL "ARCH")
    # The key beside the program's data, the server list in pacman.d, and the install script that writes the section
    # into pacman.conf and trusts the key (packaging/sources/tidystick.install.in).
    set(TIDYSTICK_REPOSITORY_KEYRING ${TIDYSTICK_PACKAGE_PREFIX}/${CMAKE_INSTALL_DATADIR}/tidystick/tidystick.key)
    set(TIDYSTICK_REPOSITORY_MIRRORLIST /etc/pacman.d/tidystick-mirrorlist)
    set(TIDYSTICK_REPOSITORY_MARK "# Added by the tidystick package, removed with it")
    # The line the setup package put above its section.
    set(TIDYSTICK_REPOSITORY_SETUP_MARK "# Added by the ${TIDYSTICK_REPOSITORY_SETUP_PACKAGE} package, removed with it")
    install(FILES ${TIDYSTICK_REPOSITORY_KEY} DESTINATION ${CMAKE_INSTALL_DATADIR}/tidystick RENAME tidystick.key)
    configure_file(packaging/sources/tidystick-mirrorlist.in "${TIDYSTICK_PACKAGING_OUT}/tidystick-mirrorlist" @ONLY)
    install(FILES "${TIDYSTICK_PACKAGING_OUT}/tidystick-mirrorlist" DESTINATION /etc/pacman.d)
    configure_file(packaging/sources/tidystick.install.in "${TIDYSTICK_PACKAGING_OUT}/tidystick.install" @ONLY)
    configure_file(packaging/arch/PKGBUILD.in "${TIDYSTICK_PACKAGING_OUT}/PKGBUILD" @ONLY)
    return()
endif()

set(CPACK_GENERATOR ${TIDYSTICK_PACKAGE_FORMAT})
set(CPACK_PACKAGE_NAME tidystick)
set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
set(CPACK_PACKAGE_CONTACT ${TIDYSTICK_MAINTAINER})
set(CPACK_PACKAGE_HOMEPAGE_URL ${TIDYSTICK_HOMEPAGE_URL})
set(CPACK_PACKAGE_VENDOR "Marek Cupak")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Put the files on your USB stick or SD card in order")
set(CPACK_PACKAGE_DESCRIPTION "Copies files onto a USB stick or SD card and sets the order a player\nfollows: by name, track number or date, or by dragging. Renames and\ndeletes entries, puts numbers before the names, empties the trash,\nrenames the drive, previews audio files, converts them to other\nformats and shows the details of the stick or card. Works on the\nplugged-in drive without administrator rights, and never changes a\nstick that starts a computer unless you prepare it and type its name.\nCan also prepare a stick or card for a player by erasing it.")
set(CPACK_PACKAGING_INSTALL_PREFIX ${TIDYSTICK_PACKAGE_PREFIX})
set(CPACK_STRIP_FILES ON)
# Directories as 0755 whatever the packager's umask.
set(CPACK_INSTALL_DEFAULT_DIRECTORY_PERMISSIONS
    OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_SECTION utils)
set(CPACK_DEBIAN_PACKAGE_RELEASE ${TIDYSTICK_PACKAGE_RELEASE})
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
# The libraries (Qt, TagLib's libtag2) come from shlibdeps, which also names the Qt Multimedia package
# (libqt6multimedia6 on Debian 13 and on Ubuntu 26.04); that package carries the ffmpeg media plugin the player loads at
# run time. UDisks2 is reached over D-Bus, so shlibdeps cannot see it, nor the programs UDisks2 runs to prepare a drive:
# mkfs.vfat of dosfstools, mkfs.exfat of exfatprogs. Qt's own texts in Slovak and German (what its file dialog and text menus show; the window's own buttons are in the program's files) are
# loaded at run time from qt6-translations-l10n, which libqt6core6t64 recommends itself, as it does Qt's platform theme and
# image plugins through libqt6gui6. Audio files are converted by the program ffmpeg, started as a command: without it the
# conversion commands are greyed, so it is recommended, not required.
set(CPACK_DEBIAN_PACKAGE_DEPENDS "udisks2, dosfstools, exfatprogs")
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "qt6-translations-l10n, ffmpeg")
# The source for the release the package is built on (the build machine's; the .deb built on Debian 13 serves Ubuntu
# 26.04 too, whose systems then read Debian's suite, which holds the same file): deb822 in the program's data, linked
# from apt's folder of sources, so it is a package file that goes with the package and is no conffile that a removal
# would leave behind. The key beside apt's other keyrings, armored, which apt reads by the .asc ending. The setup
# package's version 2, which the repository still serves, is an empty transitional one: Breaks makes the upgrade take
# it along, so the old one's removal script, which deletes the source, never runs beside this package.
if(TIDYSTICK_PACKAGE_FORMAT STREQUAL "DEB")
    set(TIDYSTICK_REPOSITORY_SUITE "" CACHE STRING "The release the .deb's repository source names (default: the build machine's)")
    if(NOT TIDYSTICK_REPOSITORY_SUITE)
        file(STRINGS /etc/os-release tidystick_os_release REGEX "^(UBUNTU_CODENAME|VERSION_CODENAME)=")
        foreach(line ${tidystick_os_release})
            if(line MATCHES "^UBUNTU_CODENAME=\"?([a-z]+)")
                set(TIDYSTICK_REPOSITORY_SUITE ${CMAKE_MATCH_1})
                break()
            elseif(line MATCHES "^VERSION_CODENAME=\"?([a-z]+)")
                set(TIDYSTICK_REPOSITORY_SUITE ${CMAKE_MATCH_1})
            endif()
        endforeach()
    endif()
    if(NOT TIDYSTICK_REPOSITORY_SUITE IN_LIST TIDYSTICK_REPOSITORY_SUITES_DEB)
        message(FATAL_ERROR "The repository has no suite '${TIDYSTICK_REPOSITORY_SUITE}', only ${TIDYSTICK_REPOSITORY_SUITES_DEB} "
            "(packaging/repository/repository.toml): build the .deb on one of those releases or set TIDYSTICK_REPOSITORY_SUITE")
    endif()
    set(TIDYSTICK_REPOSITORY_KEYRING ${TIDYSTICK_PACKAGE_PREFIX}/${CMAKE_INSTALL_DATADIR}/keyrings/tidystick-archive-keyring.asc)
    install(FILES ${TIDYSTICK_REPOSITORY_KEY} DESTINATION ${CMAKE_INSTALL_DATADIR}/keyrings RENAME tidystick-archive-keyring.asc)
    configure_file(packaging/sources/tidystick.sources.in "${TIDYSTICK_PACKAGING_OUT}/tidystick.sources" @ONLY)
    install(FILES "${TIDYSTICK_PACKAGING_OUT}/tidystick.sources" DESTINATION ${CMAKE_INSTALL_DATADIR}/tidystick)
    file(MAKE_DIRECTORY "${TIDYSTICK_PACKAGING_OUT}/apt")
    file(CREATE_LINK ${TIDYSTICK_PACKAGE_PREFIX}/${CMAKE_INSTALL_DATADIR}/tidystick/tidystick.sources "${TIDYSTICK_PACKAGING_OUT}/apt/tidystick.sources" SYMBOLIC)
    install(FILES "${TIDYSTICK_PACKAGING_OUT}/apt/tidystick.sources" DESTINATION /etc/apt/sources.list.d)
endif()
set(CPACK_DEBIAN_PACKAGE_REPLACES "${TIDYSTICK_REPOSITORY_SETUP_PACKAGE} (<< 2)")
set(CPACK_DEBIAN_PACKAGE_BREAKS "${TIDYSTICK_REPOSITORY_SETUP_PACKAGE} (<< 2)")

# Checked with rpmlint and rpm -qlp (docs/packaging.md). CPack's own description and changelog are placeholders, so both
# are set. The Packager and Recommends tags go in as extra spec text; there is no signature.
set(CPACK_RPM_FILE_NAME RPM-DEFAULT)
set(CPACK_RPM_PACKAGE_DESCRIPTION "${CPACK_PACKAGE_DESCRIPTION}")
configure_file(packaging/changelog.rpm.in "${TIDYSTICK_PACKAGING_OUT}/changelog.rpm" @ONLY)
# Qt's own texts in Slovak and German are loaded at run time from qt6-qttranslations; a weak dependency, which dnf
# installs unless told not to, and the program runs in English without it. CPack's manual lists no variable for
# Recommends (CMake 4.2 and later read CPACK_RPM_PACKAGE_RECOMMENDS all the same), so it goes in as spec text, which
# every CMake of the supported range copies; setting both would emit the tag twice. The program ffmpeg converts audio files;
# named by its path, as Fedora's ffmpeg-free and RPM Fusion's ffmpeg both hold it.
set(CPACK_RPM_SPEC_MORE_DEFINE "Packager: ${TIDYSTICK_MAINTAINER}\nRecommends: qt6-qttranslations\nRecommends: /usr/bin/ffmpeg")
set(CPACK_RPM_CHANGELOG_FILE "${TIDYSTICK_PACKAGING_OUT}/changelog.rpm")
set(CPACK_RPM_PACKAGE_RELEASE ${TIDYSTICK_PACKAGE_RELEASE})
set(CPACK_RPM_PACKAGE_LICENSE "GPL-3.0-or-later")
# The libraries come from rpm's own dependency scan. UDisks2 is reached over D-Bus and runs the programs of the others.
# qt6-qtmultimedia is named for the audio previews: the scan finds the linked library alone, and the package also
# carries the ffmpeg media plugin the player loads at run time (Fedora 44's repository has no separate ffmpeg plugin
# package; the plugin is in qt6-qtmultimedia, as `dnf repoquery -l` shows). hicolor-icon-theme owns the icon folders
# the package installs into.
set(CPACK_RPM_PACKAGE_REQUIRES "udisks2, dosfstools, exfatprogs, qt6-qtmultimedia, hicolor-icon-theme")
# Directories other packages own (filesystem, hicolor-icon-theme, man): the package lists only its own files there.
set(CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
    /usr/share/applications /usr/share/licenses /usr/share/metainfo /usr/share/man /usr/share/man/man1 /usr/share/icons
    /usr/share/icons/hicolor /usr/share/icons/hicolor/scalable /usr/share/icons/hicolor/scalable/apps)
# tidystick_icon_sizes is CMakeLists.txt's list; 512 is installed beside it.
foreach(size ${tidystick_icon_sizes} 512)
    list(APPEND CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION
        /usr/share/icons/hicolor/${size}x${size} /usr/share/icons/hicolor/${size}x${size}/apps)
endforeach()
# The repository's dnf file and its key, where dnf and rpm look for them; the dnf file is the admin's to change, so a
# changed one is kept at an update. Obsoletes: dnf's upgrade replaces the tidystick-repository package of 1.2.3 and
# before by this one, which holds the same two files.
if(TIDYSTICK_PACKAGE_FORMAT STREQUAL "RPM")
    set(TIDYSTICK_REPOSITORY_KEYRING /etc/pki/rpm-gpg/RPM-GPG-KEY-tidystick)
    install(FILES ${TIDYSTICK_REPOSITORY_KEY} DESTINATION /etc/pki/rpm-gpg RENAME RPM-GPG-KEY-tidystick)
    configure_file(packaging/sources/tidystick.repo.in "${TIDYSTICK_PACKAGING_OUT}/tidystick.repo" @ONLY)
    install(FILES "${TIDYSTICK_PACKAGING_OUT}/tidystick.repo" DESTINATION /etc/yum.repos.d)
    set(CPACK_RPM_USER_FILELIST "%config(noreplace) /etc/yum.repos.d/tidystick.repo")
    list(APPEND CPACK_RPM_EXCLUDE_FROM_AUTO_FILELIST_ADDITION /etc/yum.repos.d /etc/pki /etc/pki/rpm-gpg)
    set(CPACK_RPM_PACKAGE_OBSOLETES "${TIDYSTICK_REPOSITORY_SETUP_PACKAGE} < 2")
endif()
include(CPack)
