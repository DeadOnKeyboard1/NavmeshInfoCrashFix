cmake_minimum_required(VERSION 3.28)

if(POLICY CMP0135)
	cmake_policy(SET CMP0135 NEW)
endif()

project(
	NavmeshInfoCrashFix
	VERSION 2.1.1
	LANGUAGES CXX
)

option(BUILD_MOD_TESTS "Build standalone host unit tests for navmesh guard logic." ON)
option(NICF_PRIVACY_PATHMAP "Remap local source and toolchain path prefixes to >DoK< in compiler metadata." ON)

# Remap local workspace/toolchain paths to >DoK< in compiler metadata cleanly (single
# /experimental:deterministic /pathmap: mapping avoids MSVC PCH crashes on overlapping/multiple maps).
if(MSVC AND NICF_PRIVACY_PATHMAP AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "19.30")
	get_filename_component(_nicf_map_root "${CMAKE_CURRENT_SOURCE_DIR}" DIRECTORY)
	string(LENGTH "${_nicf_map_root}" _nicf_parent_len)
	if(_nicf_parent_len LESS_EQUAL 3)
		set(_nicf_map_root "${CMAKE_CURRENT_SOURCE_DIR}")
	endif()
	file(TO_NATIVE_PATH "${_nicf_map_root}" _nicf_map_native)
	string(REGEX REPLACE "[\\\\/]+$" "" _nicf_map_native "${_nicf_map_native}")
	add_compile_options(
		/experimental:deterministic
		"/pathmap:${_nicf_map_native}=>DoK<"
	)
	if(DEFINED ENV{USERPROFILE} AND NOT "$ENV{USERPROFILE}" STREQUAL "")
		file(TO_NATIVE_PATH "$ENV{USERPROFILE}" _nicf_user_native)
		string(REGEX REPLACE "[\\\\/]+$" "" _nicf_user_native "${_nicf_user_native}")
		string(TOLOWER "${_nicf_map_native}" _nicf_map_lower)
		string(TOLOWER "${_nicf_user_native}" _nicf_user_lower)
		if(NOT _nicf_map_lower STREQUAL _nicf_user_lower)
			add_compile_options("/d1trimfile:${_nicf_user_native}\\")
		endif()
	endif()
endif()

if(MSVC)
	set(CMAKE_MSVC_DEBUG_INFORMATION_FORMAT "Embedded")
	# Upgrade RelWithDebInfo inlining (/Ob1 -> /Ob2) so small C++20/23 atomic wrappers and
	# guard helpers inline completely while keeping /DEBUG:FULL symbols intact.
	if(DEFINED CMAKE_CXX_FLAGS_RELWITHDEBINFO)
		string(REPLACE "/Ob1" "/Ob2" CMAKE_CXX_FLAGS_RELWITHDEBINFO "${CMAKE_CXX_FLAGS_RELWITHDEBINFO}")
	endif()
endif()

# Enforce flat-rim multi-targeting (SE 1.5.97 + AE 1.6.x/1.7.x; VR disabled).
set(ENABLE_SKYRIM_SE ON CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_AE ON CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_VR OFF CACHE BOOL "" FORCE)
set(SKSE_SUPPORT_XBYAK OFF CACHE BOOL "" FORCE)
set(SKSE_SUPPORT_PATCH_SAFETY ON CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)

# Locate CommonLibSSE-NG (pinned upstream release v19.0.0) from CLI, environment, local checkout, or package.
if(NOT DEFINED COMMONLIB_ROOT OR "${COMMONLIB_ROOT}" STREQUAL "")
	if(DEFINED ENV{COMMONLIB_SSE_PATH} AND NOT "$ENV{COMMONLIB_SSE_PATH}" STREQUAL "")
		set(COMMONLIB_ROOT "$ENV{COMMONLIB_SSE_PATH}")
	elseif(DEFINED ENV{SKSE_COMMONLIB_SOURCE_ROOT} AND NOT "$ENV{SKSE_COMMONLIB_SOURCE_ROOT}" STREQUAL "")
		set(COMMONLIB_ROOT "$ENV{SKSE_COMMONLIB_SOURCE_ROOT}")
	elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/extern/CommonLibSSE-NG/CMakeLists.txt")
		set(COMMONLIB_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/extern/CommonLibSSE-NG")
	endif()
endif()

if(DEFINED COMMONLIB_ROOT AND NOT "${COMMONLIB_ROOT}" STREQUAL "")
	if(NOT EXISTS "${COMMONLIB_ROOT}/CMakeLists.txt")
		message(FATAL_ERROR "COMMONLIB_ROOT does not contain CMakeLists.txt: ${COMMONLIB_ROOT}")
	endif()
	add_subdirectory("${COMMONLIB_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/commonlib" EXCLUDE_FROM_ALL)
	include("${COMMONLIB_ROOT}/cmake/CommonLibSSE.cmake")
else()
	find_package(CommonLibSSE CONFIG REQUIRED)
endif()

add_commonlibsse_plugin(
	"${PROJECT_NAME}"
	NAME "${PROJECT_NAME}"
	AUTHOR "DoK"
	VERSION "${PROJECT_VERSION}"
	USE_ADDRESS_LIBRARY
	SOURCES
		include/Hooks.h
		include/Localization.h
		include/NavmeshGuardLogic.h
		include/PCH.h
		include/VisualDebugger.h
		include/VisualDebuggerLogic.h
		src/Hooks.cpp
		src/Plugin.cpp
		src/VisualDebugger.cpp
)

find_package(imgui CONFIG REQUIRED)
target_link_libraries(
	"${PROJECT_NAME}"
	PRIVATE
		imgui::imgui
		d3d11
		dxgi
)

target_include_directories(
	"${PROJECT_NAME}"
	PRIVATE
		"${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_compile_features("${PROJECT_NAME}" PRIVATE cxx_std_23)
target_compile_definitions("${PROJECT_NAME}" PRIVATE NOMINMAX)
target_precompile_headers("${PROJECT_NAME}" PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include/PCH.h")

if(MSVC)
	target_compile_options(
		"${PROJECT_NAME}"
		PRIVATE
			/permissive-
			/Zc:preprocessor
			/utf-8
			/EHsc
			/W4
			/WX
			/external:anglebrackets
			/external:W0
	)
	target_link_options(
		"${PROJECT_NAME}"
		PRIVATE
			/DEBUG:FULL
			/PDBALTPATH:%_PDB%
			/BREPRO
			/OPT:REF
			/OPT:ICF
			/INCREMENTAL:NO
	)
endif()

# Copy default INI alongside the built DLL so build outputs are deployment-ready.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${PROJECT_NAME}.ini")
	add_custom_command(
		TARGET "${PROJECT_NAME}" POST_BUILD
		COMMAND ${CMAKE_COMMAND} -E copy_if_different
			"${CMAKE_CURRENT_SOURCE_DIR}/${PROJECT_NAME}.ini"
			"$<TARGET_FILE_DIR:${PROJECT_NAME}>/${PROJECT_NAME}.ini"
		COMMENT "Copying ${PROJECT_NAME}.ini next to built DLL"
	)
endif()

if(BUILD_MOD_TESTS)
	enable_testing()
	add_executable(
		NavmeshGuardTests
		tests/NavmeshGuardTests.cpp
		include/NavmeshGuardLogic.h
		include/Localization.h
		include/VisualDebuggerLogic.h
	)
	target_include_directories(
		NavmeshGuardTests
		PRIVATE
			"${CMAKE_CURRENT_SOURCE_DIR}/include"
	)
	target_compile_features(NavmeshGuardTests PRIVATE cxx_std_23)
	target_compile_definitions(NavmeshGuardTests PRIVATE NOMINMAX)
	if(MSVC)
		target_compile_options(NavmeshGuardTests PRIVATE /permissive- /Zc:preprocessor /utf-8 /EHsc /W4 /WX)
	endif()
	add_test(NAME NavmeshGuardTests COMMAND NavmeshGuardTests)
endif()
