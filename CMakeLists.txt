cmake_minimum_required(VERSION 3.16)
project(namp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(NO_GUI "Disable GUI support (cdg/lyrics windows)" OFF)
option(HAS_RECORDING "Recording" ON)
option(DEVBUILD "Build dev variant as nmp123 using dev/ sources" OFF)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)

set(QT_COMPONENTS Core Multimedia)
if(NOT NO_GUI)
    list(APPEND QT_COMPONENTS Network Widgets)
endif()

find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS ${QT_COMPONENTS})
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS ${QT_COMPONENTS})

if(DEVBUILD)
    set(TARGET_NAME nmp123)
else()
    set(TARGET_NAME namp)
endif()

set(SOURCES
    src/audioplayer.cpp
    src/main.cpp
    src/log.cpp
    src/lyrics.cpp
    src/scrobbler.cpp
    src/spectrum.cpp
    src/util.cpp
    src/audioplayer.h
    src/common.h
    src/log.h
    src/lyrics.h
    src/scrobbler.h
    src/spectrum.h
    src/uikeyhandler.h
    src/uiview.h
    src/util.h
    src/version.h
)

if(DEVBUILD)
    list(APPEND SOURCES dev/uikeyhandler.cpp dev/uiview.cpp)
else()
    list(APPEND SOURCES src/uicolorconfig.cpp src/uicolorconfig.h src/uikeyhandler.cpp src/uiview.cpp)

    # Embedded color themes - listed in themes/index.txt, which is a configure
    # dependency so that adding or removing a theme updates the DEPENDS list.
    include(utils/embedutil.cmake)
    set(GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
    set(THEMES_HEADER "${GENERATED_DIR}/themes.h")
    set(THEMES_INDEX "${CMAKE_CURRENT_SOURCE_DIR}/themes/index.txt")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${THEMES_INDEX}")
    embed_theme_names("${THEMES_INDEX}" THEME_NAMES)
    set(THEME_FILES "")
    foreach(THEME_NAME ${THEME_NAMES})
        list(APPEND THEME_FILES "themes/${THEME_NAME}.conf")
    endforeach()
    add_custom_command(
        OUTPUT "${THEMES_HEADER}"
        COMMAND "${CMAKE_COMMAND}"
                -DTHEMES_DIR=${CMAKE_CURRENT_SOURCE_DIR}/themes
                -DOUT_FILE=${THEMES_HEADER}
                -P ${CMAKE_CURRENT_SOURCE_DIR}/utils/embedthemes.cmake
        DEPENDS themes/index.txt ${THEME_FILES} utils/embedthemes.cmake utils/embedutil.cmake
        COMMENT "Embedding themes"
        VERBATIM
    )
    list(APPEND SOURCES ${THEMES_HEADER} src/theme.cpp src/theme.h)
endif()

if(NOT NO_GUI)
    list(APPEND SOURCES
        ext/cdgdeck/cdg.cpp
        ext/cdgdeck/cdg.h
        src/cdgwindow.cpp
        src/cdgwindow.h
        src/lyricscache.cpp
        src/lyricscache.h
        src/lyricsprovider.cpp
        src/lyricsprovider.h
        src/lyricswindow.cpp
        src/lyricswindow.h
        res/namp.qrc
    )
endif()

if(APPLE)
    enable_language(OBJCXX)
    if(NOT NO_GUI)
        list(APPEND SOURCES src/macdock.h src/macdock.mm)
    endif()
endif()

# Recording (namp --record) - optional, needs libmp3lame and on Linux also
# libpulse, and is switched off if they are not present
if(HAS_RECORDING)
    set(RECORDING_MISSING "")
    find_path(LAME_INCLUDE_DIR lame/lame.h
        HINTS /usr/local/opt/lame/include /opt/homebrew/opt/lame/include)
    find_library(LAME_LIBRARY mp3lame
        HINTS /usr/local/opt/lame/lib /opt/homebrew/opt/lame/lib)
    if(NOT LAME_INCLUDE_DIR OR NOT LAME_LIBRARY)
        list(APPEND RECORDING_MISSING "libmp3lame")
    endif()
    if(NOT APPLE)
        find_path(PULSE_INCLUDE_DIR pulse/pulseaudio.h)
        find_library(PULSE_LIBRARY pulse)
        if(NOT PULSE_INCLUDE_DIR OR NOT PULSE_LIBRARY)
            list(APPEND RECORDING_MISSING "libpulse")
        endif()
    endif()
    if(RECORDING_MISSING)
        string(REPLACE ";" ", " RECORDING_MISSING "${RECORDING_MISSING}")
        set(HAS_RECORDING OFF)
        message(STATUS "Recording: ${HAS_RECORDING} (Forced - ${RECORDING_MISSING} not found)")
    else()
        message(STATUS "Recording: ${HAS_RECORDING}")
    endif()
else()
    message(STATUS "Recording: ${HAS_RECORDING}")
endif()

if(HAS_RECORDING)
    # a library of its own, shared with the tests
    set(RECORD_SOURCES
        src/audiocapture.h
        src/mp3writer.cpp
        src/mp3writer.h
        src/recorder.cpp
        src/recorder.h
    )

    if(APPLE)
        list(APPEND RECORD_SOURCES src/audiocapture_mac.mm)
        set_source_files_properties(src/audiocapture_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    else()
        list(APPEND RECORD_SOURCES src/audiocapture_linux.cpp)
    endif()

    find_package(Threads REQUIRED)
    add_library(namprecord STATIC ${RECORD_SOURCES})
    set_target_properties(namprecord PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    target_include_directories(namprecord PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src ${LAME_INCLUDE_DIR})
    target_link_libraries(namprecord PUBLIC ${LAME_LIBRARY} Threads::Threads)

    if(APPLE)
        target_link_libraries(namprecord PUBLIC "-framework CoreAudio" "-framework Foundation")
    else()
        target_include_directories(namprecord PUBLIC ${PULSE_INCLUDE_DIR})
        target_link_libraries(namprecord PUBLIC ${PULSE_LIBRARY})
    endif()
endif()

add_executable(${TARGET_NAME} ${SOURCES})

set_target_properties(${TARGET_NAME} PROPERTIES
    MACOSX_BUNDLE OFF
    WIN32_EXECUTABLE OFF
)

target_include_directories(${TARGET_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

if(NOT DEVBUILD)
    target_compile_definitions(${TARGET_NAME} PRIVATE HAS_BUNDLED_THEMES)
    target_include_directories(${TARGET_NAME} PRIVATE ${GENERATED_DIR})
endif()

if(NOT NO_GUI)
    target_compile_definitions(${TARGET_NAME} PRIVATE HAS_GUI)
    target_include_directories(${TARGET_NAME} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/ext/cdgdeck
    )
endif()

target_link_libraries(${TARGET_NAME} PRIVATE
    Qt${QT_VERSION_MAJOR}::Core
    Qt${QT_VERSION_MAJOR}::Multimedia
    ncursesw
    tag
)

if(HAS_RECORDING)
    target_compile_definitions(${TARGET_NAME} PRIVATE HAS_RECORDING)
    target_link_libraries(${TARGET_NAME} PRIVATE namprecord)
endif()

if(NOT NO_GUI)
    target_link_libraries(${TARGET_NAME} PRIVATE
        Qt${QT_VERSION_MAJOR}::Network
        Qt${QT_VERSION_MAJOR}::Widgets
    )
endif()

if(UNIX AND NOT APPLE)
    target_include_directories(${TARGET_NAME} PRIVATE
        /usr/include/taglib
        /usr/include/ncursesw
    )
endif()

if(APPLE)
    foreach(BREW_PREFIX /usr/local/opt /opt/homebrew/opt)
        if(EXISTS ${BREW_PREFIX}/ncurses)
            target_include_directories(${TARGET_NAME} PRIVATE ${BREW_PREFIX}/ncurses/include)
            target_link_directories(${TARGET_NAME} PRIVATE ${BREW_PREFIX}/ncurses/lib)
        endif()
        if(EXISTS ${BREW_PREFIX}/taglib)
            target_include_directories(${TARGET_NAME} PRIVATE ${BREW_PREFIX}/taglib/include/taglib)
            target_link_directories(${TARGET_NAME} PRIVATE ${BREW_PREFIX}/taglib/lib)
        endif()
    endforeach()
    target_compile_definitions(${TARGET_NAME} PRIVATE _XOPEN_SOURCE_EXTENDED=1)
    target_link_options(${TARGET_NAME} PRIVATE
        "LINKER:-sectcreate,__TEXT,__info_plist,${CMAKE_CURRENT_SOURCE_DIR}/res/InfoNoDock.plist"
    )
    if(NOT NO_GUI)
        target_link_libraries(${TARGET_NAME} PRIVATE "-framework Cocoa")
    endif()
endif()

# Tests
enable_testing()
if(HAS_RECORDING)
    add_executable(namptest tests/rectest.cpp src/log.cpp)
    set_target_properties(namptest PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
    target_link_libraries(namptest PRIVATE namprecord)
    add_test(NAME namptest COMMAND namptest)
endif()

include(GNUInstallDirs)
install(TARGETS ${TARGET_NAME} RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES res/namp.1 DESTINATION ${CMAKE_INSTALL_MANDIR}/man1)
