cmake_minimum_required(VERSION 3.16)
project(synthgui LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif()
# OFF builds only synthcli, and then Qt's Widgets and Gui need not be installed
option(SYNTHGUI_GUI "build synthgui; OFF: only the command-line synthcli, which needs no graphics library" ON)
if(SYNTHGUI_GUI)
    find_package(Qt6 REQUIRED COMPONENTS Core Widgets)
else()
    find_package(Qt6 REQUIRED COMPONENTS Core)
endif()
# the converters the pipeline runs as `synthgui --tool NAME` (tools/): the bitstream path needs no Python
set(SYNTHGUI_TOOLS tools/fasm2frames/fasm2frames.cpp tools/bit2uf2/bit2uf2.cpp tools/sta_prep/sta_prep.cpp tools/bram_fom/bram_fom.cpp
    tools/pr_partial/pr_partial.cpp tools/pr_block_json/pr_block_json.cpp tools/pin_cells/pin_cells.cpp tools/at_gen/at_gen.cpp tools/at_decode/at_decode.cpp
    tools/bram_init/bram_init.cpp tools/autotune/autotune.cpp tools/embedded/embedded.cpp)
# the flow without the window (cli.cpp): QtCore only
add_executable(synthcli cli.cpp ${SYNTHGUI_TOOLS})
target_link_libraries(synthcli PRIVATE Qt6::Core)
set(SYNTHGUI_VERSION "0.1.5" CACHE STRING "version shown in the app bundle")
option(SYNTHGUI_BUNDLE "build synthgui.app (scripts/package-macos.sh) instead of the bare build/synthgui" OFF)
# The logo (assets/OpenXC7Logo.jpg; assets/make-icons.py makes the files): the window icon is in every build, the app
# bundle gets the .icns, synthgui.exe gets the .ico as a resource.
set(SYNTHGUI_RESOURCES assets/icons.qrc)
if(WIN32)
    enable_language(RC)
    set(SYNTHGUI_ICO "${CMAKE_CURRENT_SOURCE_DIR}/assets/icon/synthgui.ico")
    configure_file(assets/synthgui.rc.in "${CMAKE_CURRENT_BINARY_DIR}/synthgui.rc" @ONLY)
    list(APPEND SYNTHGUI_RESOURCES "${CMAKE_CURRENT_BINARY_DIR}/synthgui.rc")
endif()
if(SYNTHGUI_BUNDLE AND SYNTHGUI_GUI)
    set(SYNTHGUI_ICNS "${CMAKE_CURRENT_SOURCE_DIR}/assets/icon/synthgui.icns")
    set_source_files_properties("${SYNTHGUI_ICNS}" PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    add_executable(synthgui MACOSX_BUNDLE main.cpp ${SYNTHGUI_TOOLS} ${SYNTHGUI_RESOURCES} "${SYNTHGUI_ICNS}")
elseif(SYNTHGUI_GUI)
    add_executable(synthgui main.cpp ${SYNTHGUI_TOOLS} ${SYNTHGUI_RESOURCES})
endif()
if(SYNTHGUI_GUI)
    set_target_properties(synthgui PROPERTIES
        MACOSX_BUNDLE_BUNDLE_NAME "synthgui"
        MACOSX_BUNDLE_GUI_IDENTIFIER "uk.kimmitt.synthgui"
        MACOSX_BUNDLE_BUNDLE_VERSION "${SYNTHGUI_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${SYNTHGUI_VERSION}"
        MACOSX_BUNDLE_ICON_FILE "synthgui.icns"
        MACOSX_BUNDLE_COPYRIGHT "Jonathan Kimmitt")
    target_link_libraries(synthgui PRIVATE Qt6::Widgets)
    # Windows: a GUI program, so no console window opens behind it; winconsole.cpp gives --tool and --run the console
    # of the prompt they were started from. The flow starts the tools with their output on pipes, which this keeps.
    if(WIN32)
        set_target_properties(synthgui PROPERTIES WIN32_EXECUTABLE TRUE)
        target_sources(synthgui PRIVATE winconsole.cpp)
    endif()
endif()
# The third-party tools linked in (tools/embedded/): a directory of scripts/tool-objects.sh's objects, usually
# build-deps/toolobjs. Each NAME.o found is linked with the libraries its NAME.libs lists, and `synthgui --tool PROGRAM`
# runs it; the flow then starts those tools as synthgui itself, so a package is one program to sign. synthcli gets the
# same, so it runs a project the way synthgui does. Empty: none.
set(SYNTHGUI_STATIC_TOOLS "" CACHE PATH "scripts/tool-objects.sh's output directory: link the third-party tools into synthgui and synthcli")
# Linux packages (scripts/package-linux.sh): static archives in place of the tools' shared libraries (below), the C++
# runtime linked in, and with a static Qt (scripts/qt-linux.sh) its xcb and offscreen platform plugins
option(SYNTHGUI_STATIC_LIBS "Linux: link libraries statically where a static archive is installed" OFF)
if(SYNTHGUI_STATIC_LIBS AND UNIX AND NOT APPLE)
    set(static_targets synthcli)
    if(SYNTHGUI_GUI)
        list(APPEND static_targets synthgui)
    endif()
    foreach(tt ${static_targets})
        target_link_options(${tt} PRIVATE -static-libstdc++ -static-libgcc)
    endforeach()
    get_target_property(qt_type Qt6::Core TYPE)
    if(SYNTHGUI_GUI AND qt_type STREQUAL "STATIC_LIBRARY")
        qt_import_plugins(synthgui INCLUDE Qt6::QXcbIntegrationPlugin Qt6::QOffscreenIntegrationPlugin)
    endif()
endif()
if(SYNTHGUI_STATIC_TOOLS)
    set(tool_targets synthcli)
    if(SYNTHGUI_GUI)
        list(APPEND tool_targets synthgui)
    endif()
    # A tool runs on synthgui's main thread, so with synthgui's stack: on Windows the executable's header sets it, 2 MB
    # from MinGW's linker, where Verilator's recursion on a design ran out (it has 8 MB on Linux and macOS). 256 MB is
    # reserved address space only; pages are committed as the stack grows.
    if(MINGW)
        foreach(tt ${tool_targets})
            target_link_options(${tt} PRIVATE "-Wl,--stack,268435456")
        endforeach()
    endif()
    set(embedded_libs)
    foreach(t verilator nextpnr sta openfpgaloader xc7frames2bit tileverilog lvs_equiv)
        set(obj "${SYNTHGUI_STATIC_TOOLS}/${t}.o")
        set(arc "${SYNTHGUI_STATIC_TOOLS}/${t}.a")
        if(EXISTS "${arc}")
            # Windows: the tool's objects, renamed, linked whole as its own build links them (tool-objects.sh)
            foreach(tt ${tool_targets})
                target_link_libraries(${tt} PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,${arc}>")
            endforeach()
            set(obj "${arc}")
        elseif(EXISTS "${obj}")
            foreach(tt ${tool_targets})
                target_sources(${tt} PRIVATE "${obj}")
            endforeach()
            set_source_files_properties("${obj}" PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
        endif()
        if(EXISTS "${obj}")
            foreach(tt ${tool_targets})
                target_compile_definitions(${tt} PRIVATE "SYNTHGUI_TOOL_${t}")
            endforeach()
            file(STRINGS "${SYNTHGUI_STATIC_TOOLS}/${t}.libs" libs)
            foreach(lib ${libs})
                # a renamed library in the tools' directory (Windows), else as the tool's link named it
                if(NOT lib MATCHES "^-" AND NOT IS_ABSOLUTE "${lib}" AND EXISTS "${SYNTHGUI_STATIC_TOOLS}/${lib}")
                    set(lib "${SYNTHGUI_STATIC_TOOLS}/${lib}")
                endif()
                list(APPEND embedded_libs "${lib}")
            endforeach()
            string(REPLACE ";" " and " names "${tool_targets}")
            message(STATUS "${names}: ${t} linked in (${obj})")
            # nextpnr finds its chip databases in share/ beside its executable or the directory above, now synthgui's:
            # in a build tree that is build/share, linked to the share/ of the nextpnr build beside the objects
            # (build-deps/nextpnr/share). A package has share/ beside bin/ instead.
            get_filename_component(np_share "${SYNTHGUI_STATIC_TOOLS}/../nextpnr/share" ABSOLUTE)
            if(t STREQUAL "nextpnr" AND EXISTS "${np_share}" AND NOT EXISTS "${CMAKE_BINARY_DIR}/share")
                file(CREATE_LINK "${np_share}" "${CMAKE_BINARY_DIR}/share" SYMBOLIC)
            endif()
        endif()
    endforeach()
    # keep the order (a static library before what it needs), drop repeats from the end
    list(REVERSE embedded_libs)
    list(REMOVE_DUPLICATES embedded_libs)
    list(REVERSE embedded_libs)
    # macOS: Abseil's time zone code in xc7frames2bit calls CoreFoundation, which its own link gets from Abseil's CMake
    # rather than the command line tool-objects.sh reads; synthgui has it through Qt's GUI libraries, synthcli does not
    if(APPLE)
        list(APPEND embedded_libs "-framework CoreFoundation")
    endif()
    # Linux, SYNTHGUI_STATIC_LIBS: each library the tools' links named shared (Boost, Tcl, libusb, libftdi, hidapi, zlib,
    # libatomic) is linked from its static archive where one is installed, so the package does not depend on the
    # versions a distribution ships (Ubuntu 26.04 has none of 24.04's Boost). What stays shared: the C library's parts,
    # and libudev (systemd's, which every distribution has as libudev.so.1). The archives' own needs follow them.
    if(SYNTHGUI_STATIC_LIBS AND UNIX AND NOT APPLE)
        set(stay_shared c m dl pthread rt udev)
        # build-deps/prefix/lib first: archives built there because the distribution has none (hidapi)
        get_filename_component(own_archives "${SYNTHGUI_STATIC_TOOLS}/../prefix/lib" ABSOLUTE)
        function(synthgui_static_archive name dir out)
            unset(a)
            find_library(a NAMES "lib${name}.a" PATHS "${own_archives}" NO_DEFAULT_PATH NO_CACHE)
            if(NOT a AND dir)
                find_library(a NAMES "lib${name}.a" PATHS "${dir}" NO_DEFAULT_PATH NO_CACHE)
            endif()
            if(NOT a)
                find_library(a NAMES "lib${name}.a" NO_CACHE)
            endif()
            if(NOT a)  # the compiler's own: libatomic, libgomp
                execute_process(COMMAND "${CMAKE_CXX_COMPILER}" "-print-file-name=lib${name}.a"
                                OUTPUT_VARIABLE a OUTPUT_STRIP_TRAILING_WHITESPACE)
                if(NOT IS_ABSOLUTE "${a}")
                    set(a "")
                endif()
            endif()
            set(${out} "${a}" PARENT_SCOPE)
        endfunction()
        set(mapped)
        set(as_static)
        set(as_shared)
        # what the archives need after them: Boost.Iostreams' filters, libusb for libftdi and hidapi, zlib for Tcl
        foreach(lib ${embedded_libs} -lusb-1.0 -lz -lbz2 -llzma -lzstd -ludev -ldl -lm -lpthread)
            set(name "")
            set(dir "")
            if(lib MATCHES "^-l(.+)$")
                set(name "${CMAKE_MATCH_1}")
            elseif(IS_ABSOLUTE "${lib}" AND lib MATCHES "\\.so(\\.[0-9.]+)?$")
                file(REAL_PATH "${lib}" real)   # libtcl.so is libtcl8.6.so, whose archive is libtcl8.6.a
                get_filename_component(fn "${real}" NAME)
                string(REGEX REPLACE "^lib(.+)\\.so.*$" "\\1" name "${fn}")
                get_filename_component(dir "${lib}" DIRECTORY)
            endif()
            if(name STREQUAL "" OR name IN_LIST stay_shared)
                list(APPEND mapped "${lib}")
                continue()
            endif()
            synthgui_static_archive("${name}" "${dir}" a)
            if(a)
                list(APPEND mapped "${a}")
                list(APPEND as_static "${name}")
            else()
                list(APPEND mapped "${lib}")
                list(APPEND as_shared "${name}")
            endif()
        endforeach()
        set(embedded_libs ${mapped})
        list(REMOVE_DUPLICATES as_static)
        list(REMOVE_DUPLICATES as_shared)
        string(REPLACE ";" " " s "${as_static}")
        message(STATUS "tools' libraries linked statically: ${s}")
        if(as_shared)
            string(REPLACE ";" " " s "${as_shared}")
            message(STATUS "tools' libraries left shared (no static archive installed): ${s}")
        endif()
    endif()
    foreach(tt ${tool_targets})
        target_link_libraries(${tt} PRIVATE ${embedded_libs})
    endforeach()
endif()
# Windows: Qt, its plugins and every other DLL the build loads beside the programs, so they also start from File
# Explorer (MSYS2's and the Qt kit's DLLs are not on the system PATH). SYNTHGUI_DEPLOY=OFF to skip.
option(SYNTHGUI_DEPLOY "Windows: copy the DLLs the programs need beside them after each build" ON)
if(WIN32 AND SYNTHGUI_DEPLOY)
    get_target_property(qmake Qt6::qmake IMPORTED_LOCATION)
    get_filename_component(qtbin "${qmake}" DIRECTORY)
    get_filename_component(cxxbin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_program(WINDEPLOYQT NAMES windeployqt6 windeployqt HINTS "${qtbin}" REQUIRED)
    set(deploy synthcli)
    if(SYNTHGUI_GUI)
        list(APPEND deploy synthgui)
        add_dependencies(synthgui synthcli)  # both deploy into the same directory: one at a time
    endif()
    foreach(target ${deploy})
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${WINDEPLOYQT}" --no-translations --no-system-d3d-compiler --no-opengl-sw --verbose 0
                    "$<TARGET_FILE:${target}>"
            COMMAND "${CMAKE_COMMAND}" "-DEXE=$<TARGET_FILE:${target}>" "-DDIRS=${qtbin};${cxxbin}"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/windows-deploy.cmake"
            VERBATIM)
    endforeach()
endif()

