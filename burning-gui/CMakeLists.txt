cmake_minimum_required(VERSION 3.21)
project(PceDiscBurner VERSION 1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.2 REQUIRED COMPONENTS Widgets)
find_program(PCE_GNU_MAKE NAMES gmake make REQUIRED)
find_program(PCE_BASH NAMES bash REQUIRED)

option(PCE_BUILD_APPIMAGE "Enable the AppImage packaging target" OFF)
set(PCE_APPIMAGE_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}" CACHE PATH
    "Directory for the generated AppImage")

set(PCE_BURN_BACKEND_JOBS 2 CACHE STRING "Parallel jobs for vendored Cdrdao")
set(PCE_VENDOR_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../vendor")
set(PCE_BACKEND_DIR "${CMAKE_CURRENT_BINARY_DIR}/backends")
set(PCE_VENDOR_BUILD_DIR "${CMAKE_CURRENT_BINARY_DIR}/vendor-build")
set(PCE_VENDOR_CDRDAO "${PCE_BACKEND_DIR}/cdrdao")
set(PCE_VENDOR_CDRECORD "${PCE_BACKEND_DIR}/cdrecord")
set(PCE_VENDOR_READCD "${PCE_BACKEND_DIR}/readcd")

add_custom_command(
    OUTPUT "${PCE_VENDOR_CDRDAO}" "${PCE_VENDOR_CDRECORD}" "${PCE_VENDOR_READCD}"
    COMMAND "${PCE_BASH}" "${CMAKE_CURRENT_SOURCE_DIR}/build-vendor-backends.sh"
            "${PCE_VENDOR_DIR}" "${PCE_VENDOR_BUILD_DIR}" "${PCE_BACKEND_DIR}"
            "${PCE_GNU_MAKE}" "${PCE_BURN_BACKEND_JOBS}"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/build-vendor-backends.sh"
        "${CMAKE_CURRENT_SOURCE_DIR}/patches/cdrtools-mode1-2352.patch"
        "${CMAKE_CURRENT_SOURCE_DIR}/patches/cdrtools-shorttrack-cue.patch"
        "${CMAKE_CURRENT_SOURCE_DIR}/patches/cdrtools-mode1-raw-cue-dataform.patch"
        "${PCE_VENDOR_DIR}/cdrdao-1.2.6.tar.bz2"
        "${PCE_VENDOR_DIR}/cdrtools-3.02a09.tar.bz2"
        "${PCE_VENDOR_DIR}/SHA256SUMS"
    VERBATIM
    COMMENT "Building bundled Cdrdao and CDRtools backends")

add_custom_target(vendor-disc-tools DEPENDS
    "${PCE_VENDOR_CDRDAO}" "${PCE_VENDOR_CDRECORD}" "${PCE_VENDOR_READCD}")

add_executable(pce-disc-burner main.cpp)
target_link_libraries(pce-disc-burner PRIVATE Qt6::Widgets)
add_dependencies(pce-disc-burner vendor-disc-tools)

install(TARGETS pce-disc-burner RUNTIME DESTINATION bin)
install(PROGRAMS "${PCE_VENDOR_CDRDAO}" "${PCE_VENDOR_CDRECORD}" "${PCE_VENDOR_READCD}"
        DESTINATION bin/backends)
install(FILES appimage/pce-disc-burner.desktop DESTINATION share/applications)
install(FILES appimage/pc-engine-pc-fx-disc-burner.svg
        DESTINATION share/icons/hicolor/scalable/apps)

if(PCE_BUILD_APPIMAGE)
    find_program(PCE_CURL NAMES curl REQUIRED)
    get_filename_component(PCE_QT_PREFIX "${Qt6Core_DIR}/../../.." ABSOLUTE)
    if(EXISTS "${PCE_QT_PREFIX}/bin/qmake6")
        set(PCE_QMAKE "${PCE_QT_PREFIX}/bin/qmake6")
    elseif(EXISTS "${PCE_QT_PREFIX}/bin/qmake")
        set(PCE_QMAKE "${PCE_QT_PREFIX}/bin/qmake")
    else()
        find_program(PCE_QMAKE NAMES qmake6 qmake REQUIRED)
    endif()
    set(PCE_APPIMAGE_TOOLS_DIR "${CMAKE_CURRENT_BINARY_DIR}/appimage-tools")
    add_custom_target(pce-disc-burner-appimage
        COMMAND "${PCE_BASH}" "${CMAKE_CURRENT_SOURCE_DIR}/build-appimage.sh"
                "${CMAKE_CURRENT_BINARY_DIR}"
                "${PCE_APPIMAGE_TOOLS_DIR}"
                "${PCE_APPIMAGE_OUTPUT_DIR}"
                "${PROJECT_VERSION}"
                "${PCE_QMAKE}"
                "${PCE_CURL}"
        DEPENDS pce-disc-burner
        USES_TERMINAL
        VERBATIM
        COMMENT "Packaging the self-contained Qt 6 AppImage")
endif()
