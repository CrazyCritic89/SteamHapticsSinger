cmake_minimum_required(VERSION 3.21)

#Windows builds link everything statically so the executables run on their own
if(CMAKE_HOST_WIN32 AND NOT DEFINED VCPKG_TARGET_TRIPLET)
	set(VCPKG_TARGET_TRIPLET x64-windows-static CACHE STRING "")
endif()

project(SteamHapticsSinger LANGUAGES C CXX)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC AND VCPKG_TARGET_TRIPLET MATCHES "static" AND NOT VCPKG_TARGET_TRIPLET MATCHES "static-md")
	set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
	set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig QUIET)

find_package(hidapi CONFIG QUIET)
if(TARGET hidapi::hidapi)
	set(HIDAPI_TARGET hidapi::hidapi)
elseif(TARGET hidapi::hidapi-hidraw)
	set(HIDAPI_TARGET hidapi::hidapi-hidraw)
elseif(PkgConfig_FOUND)
	pkg_check_modules(HIDAPI_HIDRAW QUIET IMPORTED_TARGET hidapi-hidraw)
	if(TARGET PkgConfig::HIDAPI_HIDRAW)
		set(HIDAPI_TARGET PkgConfig::HIDAPI_HIDRAW)
	else()
		pkg_check_modules(HIDAPI QUIET IMPORTED_TARGET hidapi)
		if(TARGET PkgConfig::HIDAPI)
			set(HIDAPI_TARGET PkgConfig::HIDAPI)
		endif()
	endif()
endif()

find_package(libusb CONFIG QUIET)
if(TARGET libusb::libusb)
	set(LIBUSB_TARGET libusb::libusb)
elseif(TARGET libusb)
	set(LIBUSB_TARGET libusb)
elseif(PkgConfig_FOUND)
	pkg_check_modules(LIBUSB QUIET IMPORTED_TARGET libusb-1.0)
	if(TARGET PkgConfig::LIBUSB)
		set(LIBUSB_TARGET PkgConfig::LIBUSB)
	endif()
endif()

if(NOT LIBUSB_TARGET)
	find_path(LIBUSB_INCLUDE_DIR libusb.h PATH_SUFFIXES libusb-1.0)
	if(_VCPKG_INSTALLED_DIR AND VCPKG_TARGET_TRIPLET)
		set(libusbRoot "${_VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
		find_library(LIBUSB_LIBRARY_RELEASE NAMES usb-1.0 libusb-1.0 PATHS "${libusbRoot}/lib" NO_DEFAULT_PATH)
		find_library(LIBUSB_LIBRARY_DEBUG NAMES usb-1.0 libusb-1.0 PATHS "${libusbRoot}/debug/lib" NO_DEFAULT_PATH)
	else()
		find_library(LIBUSB_LIBRARY_RELEASE NAMES usb-1.0 libusb-1.0)
	endif()
	if(LIBUSB_INCLUDE_DIR AND LIBUSB_LIBRARY_RELEASE)
		add_library(libusb-imported UNKNOWN IMPORTED)
		set_target_properties(libusb-imported PROPERTIES
			IMPORTED_LOCATION "${LIBUSB_LIBRARY_RELEASE}"
			INTERFACE_INCLUDE_DIRECTORIES "${LIBUSB_INCLUDE_DIR}"
		)
		if(LIBUSB_LIBRARY_DEBUG)
			set_target_properties(libusb-imported PROPERTIES IMPORTED_LOCATION_DEBUG "${LIBUSB_LIBRARY_DEBUG}")
		endif()
		if(WIN32)
			set_property(TARGET libusb-imported PROPERTY INTERFACE_LINK_LIBRARIES advapi32)
		endif()
		set(LIBUSB_TARGET libusb-imported)
	endif()
endif()

if(NOT HIDAPI_TARGET OR NOT LIBUSB_TARGET)
	message(FATAL_ERROR
		"hidapi and libusb are required. Install them with your platform package manager "
		"or configure Windows with the provided vcpkg manifest.")
endif()

find_package(glfw3 CONFIG REQUIRED)
if(TARGET glfw)
	set(GLFW_TARGET glfw)
elseif(TARGET glfw3::glfw)
	set(GLFW_TARGET glfw3::glfw)
else()
	message(FATAL_ERROR "The glfw3 package did not provide a supported CMake target.")
endif()
find_package(OpenGL REQUIRED)

set(IMGUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/imgui")
if(NOT EXISTS "${IMGUI_DIR}/imgui.cpp")
	include(FetchContent)
	FetchContent_Declare(imgui
		GIT_REPOSITORY https://github.com/ocornut/imgui.git
		GIT_TAG 9f7d8086fe653cf12b8c83961effd8e53a88d4ad
		GIT_SHALLOW FALSE
	)
	FetchContent_GetProperties(imgui)
	if(NOT imgui_POPULATED)
		FetchContent_Populate(imgui)
	endif()
	set(IMGUI_DIR "${imgui_SOURCE_DIR}")
endif()

add_executable(steam-haptics-singer
	main.cpp
	midifile/midifile.c
)
target_include_directories(steam-haptics-singer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(steam-haptics-singer PRIVATE ${HIDAPI_TARGET} ${LIBUSB_TARGET} Threads::Threads)

add_library(steam-haptics-singer-imgui STATIC
	${IMGUI_DIR}/imgui.cpp
	${IMGUI_DIR}/imgui_draw.cpp
	${IMGUI_DIR}/imgui_tables.cpp
	${IMGUI_DIR}/imgui_widgets.cpp
	${IMGUI_DIR}/backends/imgui_impl_glfw.cpp
	${IMGUI_DIR}/backends/imgui_impl_opengl2.cpp
	${IMGUI_DIR}/misc/cpp/imgui_stdlib.cpp
)
target_include_directories(steam-haptics-singer-imgui PUBLIC ${IMGUI_DIR})
target_link_libraries(steam-haptics-singer-imgui PUBLIC ${GLFW_TARGET} OpenGL::GL)

#The gain curves are built into the GUI, a gaincurve folder next to the executable still takes priority
foreach(curve JUPITER TRITON_RUMBLE TRITON_TRACKPADS)
	if(curve STREQUAL "JUPITER")
		set(curveFile "Jupiter.txt")
	elseif(curve STREQUAL "TRITON_RUMBLE")
		set(curveFile "Triton_Rumble.txt")
	else()
		set(curveFile "Triton_Trackpads.txt")
	endif()
	file(READ "${CMAKE_CURRENT_SOURCE_DIR}/gaincurve/${curveFile}" GAIN_CURVE_${curve})
	string(REGEX REPLACE "[ \t\r\n]" "" GAIN_CURVE_${curve} "${GAIN_CURVE_${curve}}")
	set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/gaincurve/${curveFile}")
endforeach()
configure_file(gui/gain_curves.h.in "${CMAKE_CURRENT_BINARY_DIR}/gain_curves.h" @ONLY)

#The player is compiled a second time with a different entry point so the GUI can carry it
add_library(steam-haptics-singer-player OBJECT
	main.cpp
	midifile/midifile.c
)
target_compile_definitions(steam-haptics-singer-player PRIVATE
	STEAM_HAPTICS_EMBEDDED_GAIN_CURVES
	main=steam_haptics_singer_main
)
target_include_directories(steam-haptics-singer-player PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(steam-haptics-singer-player PRIVATE ${HIDAPI_TARGET} ${LIBUSB_TARGET})

if(WIN32)
	file(TO_CMAKE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/Assets/steam_haptics_singer.ico" APP_ICON_RESOURCE_PATH)
	configure_file(gui/app_icon.rc.in "${CMAKE_CURRENT_BINARY_DIR}/steam-haptics-singer-icon.rc" @ONLY)
	add_executable(steam-haptics-singer-gui WIN32
		gui/main.cpp
		"${CMAKE_CURRENT_BINARY_DIR}/steam-haptics-singer-icon.rc"
		$<TARGET_OBJECTS:steam-haptics-singer-player>
	)
	target_link_libraries(steam-haptics-singer-gui PRIVATE ole32 shell32 uuid)
else()
	add_executable(steam-haptics-singer-gui
		gui/main.cpp
		$<TARGET_OBJECTS:steam-haptics-singer-player>
	)
endif()
target_include_directories(steam-haptics-singer-gui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(steam-haptics-singer-gui PRIVATE
	steam-haptics-singer-imgui
	${HIDAPI_TARGET}
	${LIBUSB_TARGET}
	Threads::Threads
)

if(APPLE)
	enable_language(OBJCXX)
	find_library(APPKIT_FRAMEWORK AppKit REQUIRED)
	target_sources(steam-haptics-singer-gui PRIVATE gui/mac_platform.mm)
	target_link_libraries(steam-haptics-singer-gui PRIVATE ${APPKIT_FRAMEWORK})
endif()

#The terminal player reads gaincurve/ from its working directory
add_custom_command(TARGET steam-haptics-singer POST_BUILD
	COMMAND ${CMAKE_COMMAND} -E copy_directory
		"${CMAKE_CURRENT_SOURCE_DIR}/gaincurve"
		"$<TARGET_FILE_DIR:steam-haptics-singer>/gaincurve"
)

