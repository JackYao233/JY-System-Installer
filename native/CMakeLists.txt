cmake_minimum_required(VERSION 3.20)
project(JYSystemInstallerNative LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_definitions(UNICODE _UNICODE _WIN32_WINNT=0x0A00 WINVER=0x0A00)

add_executable(jy_envcheck envcheck.cpp)

add_executable(jy_partition_check partition_check.cpp)
target_include_directories(jy_partition_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(jy_partition_check PRIVATE setupapi ole32)

# Engine + task parser: no device access of its own.
add_library(jy_install_core STATIC install/task.cpp install/engine.cpp install/wim_xml.cpp install/staging.cpp install/iso_layout.cpp install/split_image.cpp install/carve.cpp install/portable.cpp install/pe_prepare.cpp)
target_include_directories(jy_install_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Simulation self-test. Links ONLY the core and a fake system; it contains no
# code that can format, apply images or change boot configuration.
add_executable(jy_install_selftest install/selftest.cpp setup/pack_format.cpp)
target_link_libraries(jy_install_selftest PRIVATE jy_install_core)

# Real executor. --execute is destructive: run it only inside an isolated VM
# with disposable virtual disks (see AGENTS.md).
add_library(jy_win_system STATIC install/win_system.cpp install/wipe.cpp install/partition_space.cpp install/portable_disk.cpp)
target_link_libraries(jy_win_system PUBLIC jy_install_core setupapi ole32 oleaut32 wbemuuid bcrypt shell32 advapi32 virtdisk)
add_executable(jy_install install/main.cpp)
target_link_libraries(jy_install PRIVATE jy_win_system)

# Installer window. Same engine and real system as jy_install, plus a --demo mode with
# fictional disks for previewing on any PC. Executing still needs JY_INSTALL_ALLOW_WRITE=1.
# Common Controls v6 is activated at runtime (see main_gui.cpp), so no manifest is needed for it.
add_executable(jy_install_gui WIN32 gui/main_gui.cpp)
target_link_libraries(jy_install_gui PRIVATE jy_win_system comctl32 comdlg32 imm32)

# Runs inside the WinPE prepared by "replace the current system" and performs that one install.
add_executable(jy_install_pe WIN32 gui/main_pe.cpp)
target_link_libraries(jy_install_pe PRIVATE jy_win_system comctl32)

# 1: setup/jy.ico, the programs as files. 2: setup/jy-window.ico, their windows (title bar, taskbar).
# Compiled while configuring (again whenever an icon changes), because
# CLion's bundled windres only works with its own folder in PATH and without spaces in the names it is given.
# Everything also works without the icon.
if(MINGW)
    get_filename_component(icon_tools "${CMAKE_CXX_COMPILER}" DIRECTORY)
    configure_file(setup/jy.ico jy.ico COPYONLY)
    configure_file(setup/jy-window.ico jy-window.ico COPYONLY)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/icon.rc" "1 ICON \"jy.ico\"\n2 ICON \"jy-window.ico\"\n")
    file(REMOVE "${CMAKE_CURRENT_BINARY_DIR}/icon.o")
    set(saved_path "$ENV{PATH}")
    set(ENV{PATH} "${icon_tools};${saved_path}")
    execute_process(COMMAND "${icon_tools}/windres" icon.rc icon.o WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" RESULT_VARIABLE icon_result ERROR_VARIABLE icon_error)
    set(ENV{PATH} "${saved_path}")
    if(icon_result EQUAL 0)
        target_sources(jy_install_gui PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/icon.o")
        target_sources(jy_install_pe PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/icon.o")
        set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/icon.o" PROPERTIES EXTERNAL_OBJECT TRUE)
    else()
        message(WARNING "The programs are built without their icon: ${icon_error}")
    endif()
endif()

# Exercises install/wipe.cpp and applying an image around kept files, on scratch folders; test VM only,
# not part of CTest.
add_executable(jy_wipe_test vm-test/wipe_test.cpp)
target_link_libraries(jy_wipe_test PRIVATE jy_win_system)
target_link_options(jy_wipe_test PRIVATE $<$<CXX_COMPILER_ID:GNU>:-municode>)

# Windows takes 32-bit programs with "install" in their name for installers and demands elevation, unless
# a manifest says otherwise. (64-bit programs are exempt, so CLion's windres problem does not matter.)
# windres breaks on include paths with spaces, so it runs inside the build folder on relative names.
if(MINGW AND CMAKE_SIZEOF_VOID_P EQUAL 4)
    find_program(JY_WINDRES windres REQUIRED)
    configure_file(common/invoker.rc invoker.rc COPYONLY)
    configure_file(common/invoker.manifest invoker.manifest COPYONLY)
    add_custom_command(OUTPUT invoker.o COMMAND "${JY_WINDRES}" invoker.rc invoker.o
        DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/invoker.rc" "${CMAKE_CURRENT_BINARY_DIR}/invoker.manifest"
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" VERBATIM)
    foreach(target jy_envcheck jy_partition_check jy_install_selftest jy_install jy_install_gui jy_install_pe jy_wipe_test)
        target_sources(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/invoker.o")
    endforeach()
    # The starter that becomes setup.exe once the 64-bit build has appended all programs to it (setup/).
    configure_file(setup/setup.rc setup.rc COPYONLY)
    add_custom_command(OUTPUT setup.o COMMAND "${JY_WINDRES}" setup.rc setup.o
        DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/setup.rc" "${CMAKE_CURRENT_BINARY_DIR}/jy.ico" "${CMAKE_CURRENT_BINARY_DIR}/invoker.manifest"
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}" VERBATIM)
    add_executable(jy_setup_starter WIN32 setup/main_setup.cpp setup/pack_format.cpp "${CMAKE_CURRENT_BINARY_DIR}/setup.o")
    target_link_libraries(jy_setup_starter PRIVATE ole32 shell32 shlwapi advapi32)
    target_link_options(jy_setup_starter PRIVATE -static -s)
endif()

# Copy everything needed for the VMware acceptance test into one folder:
#   <build>/vm-test-bundle  ->  drag into the guest VM.
# CLion's bundled MinGW cannot link fully static (its static winpthread/msvcrt
# archives miss __intrinsic_setjmpex / __ms_vsnprintf), so the three MinGW
# runtime DLLs travel with the tools instead.
set(bundle_dir "${CMAKE_BINARY_DIR}/vm-test-bundle")
set(bundle_files
    "$<TARGET_FILE:jy_install>" "$<TARGET_FILE:jy_partition_check>" "$<TARGET_FILE:jy_install_selftest>"
    "$<TARGET_FILE:jy_install_gui>" "$<TARGET_FILE:jy_install_pe>" "${CMAKE_CURRENT_SOURCE_DIR}/vm-test/start-gui.cmd"
    "${CMAKE_CURRENT_SOURCE_DIR}/vm-test/make-task.ps1"
    "${CMAKE_CURRENT_SOURCE_DIR}/vm-test/README.md")
if(MINGW)
    get_filename_component(compiler_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    foreach(runtime libstdc++-6.dll libgcc_s_seh-1.dll libwinpthread-1.dll)
        if(EXISTS "${compiler_bin}/${runtime}")
            list(APPEND bundle_files "${compiler_bin}/${runtime}")
            # Also next to the build outputs so CLion/CTest can run them directly.
            foreach(target jy_partition_check jy_install jy_install_selftest jy_install_gui jy_install_pe)
                add_custom_command(TARGET ${target} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${compiler_bin}/${runtime}" "$<TARGET_FILE_DIR:${target}>")
            endforeach()
        endif()
    endforeach()
endif()
# 32-bit programs: build this project a second time with a 32-bit compiler (README.md), then point the
# 64-bit build at that build folder. They go into the bundle's x86 folder, where the installer looks for
# them: 32-bit Windows needs all of them, a 32-bit boot.wim needs jy_install_pe.exe.
set(JY_X86_BUILD "" CACHE PATH "Build folder of the 32-bit build to include in the bundle")
set(bundle_x86 "")
if(JY_X86_BUILD)
    foreach(name jy_install jy_partition_check jy_install_selftest jy_install_gui jy_install_pe)
        list(APPEND bundle_x86_files "${JY_X86_BUILD}/${name}.exe")
    endforeach()
    set(bundle_x86 COMMAND ${CMAKE_COMMAND} -E make_directory "${bundle_dir}/x86"
                   COMMAND ${CMAKE_COMMAND} -E copy_if_different ${bundle_x86_files} "${bundle_dir}/x86")
endif()
add_custom_target(vm_bundle ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${bundle_dir}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${bundle_files} "${bundle_dir}"
    ${bundle_x86}
    DEPENDS jy_install jy_partition_check jy_install_selftest jy_install_gui jy_install_pe
    VERBATIM)

# setup.exe for the root of an install disc and for JYPE, also the stand-alone edition. Goes to <build>/release
# together with the script that builds such a disc. Needs the 32-bit build as well.
option(JY_ALLOW_WRITE "Let the packed setup.exe really install. Off: it only rehearses, unless JY_INSTALL_ALLOW_WRITE=1 is set" OFF)
if(JY_X86_BUILD)
    add_executable(jy_pack setup/pack.cpp setup/pack_format.cpp)
    set(release_dir "${CMAKE_BINARY_DIR}/release")
    set(setup_files "${CMAKE_BINARY_DIR}/setup-files")
    set(setup_runtime "")
    if(MINGW)
        foreach(runtime libstdc++-6.dll libgcc_s_seh-1.dll libwinpthread-1.dll)
            if(EXISTS "${compiler_bin}/${runtime}")   # without debug symbols: 2 MB instead of 27
                list(APPEND setup_runtime COMMAND "${CMAKE_STRIP}" -s "${compiler_bin}/${runtime}" -o "${setup_files}/${runtime}")
            endif()
        endforeach()
        list(APPEND setup_runtime COMMAND "${CMAKE_STRIP}" -s "${setup_files}/jy_install_gui.exe" "${setup_files}/jy_install_pe.exe"
                                                             "${setup_files}/x86/jy_install_gui.exe" "${setup_files}/x86/jy_install_pe.exe")
    endif()
    set(setup_flag "")
    if(JY_ALLOW_WRITE)
        set(setup_flag COMMAND ${CMAKE_COMMAND} -E touch "${setup_files}/allow-write.flag" "${setup_files}/x86/allow-write.flag")
    endif()
    add_custom_target(release ALL
        COMMAND ${CMAKE_COMMAND} -E rm -rf "${setup_files}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${setup_files}/x86" "${release_dir}"
        COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:jy_install_gui>" "$<TARGET_FILE:jy_install_pe>" "${setup_files}"
        COMMAND ${CMAKE_COMMAND} -E copy "${JY_X86_BUILD}/jy_install_gui.exe" "${JY_X86_BUILD}/jy_install_pe.exe" "${setup_files}/x86"
        ${setup_runtime}
        ${setup_flag}
        COMMAND jy_pack "${JY_X86_BUILD}/jy_setup_starter.exe" "${setup_files}" "${release_dir}/setup.exe"
        COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/setup/make-iso.ps1" "${release_dir}"
        DEPENDS jy_install_gui jy_install_pe jy_pack VERBATIM)
    if(MINGW)
        foreach(runtime libstdc++-6.dll libgcc_s_seh-1.dll libwinpthread-1.dll)
            if(EXISTS "${compiler_bin}/${runtime}")
                add_custom_command(TARGET jy_pack POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${compiler_bin}/${runtime}" "$<TARGET_FILE_DIR:jy_pack>")
            endif()
        endforeach()
    endif()
endif()

enable_testing()
add_test(NAME simulated_partition_identity COMMAND jy_partition_check --demo)
add_test(NAME simulated_install_engine COMMAND jy_install_selftest)
