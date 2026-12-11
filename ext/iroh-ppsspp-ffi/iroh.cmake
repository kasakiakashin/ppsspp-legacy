# Builds ext/iroh-ppsspp-ffi with cargo and makes it the imported target iroh_ppsspp, for the P2P
# tunnel (Core/HLE/P2PTunnel.cpp). Included from ext/CMakeLists.txt when USE_IROH_P2P is on.
#
# Sets PPSSPP_IROH_P2P to ON when the library will be there: cargo is found and the Rust target for
# this build is installed (rustup target add <triple>). Otherwise it warns and the tunnel is left out,
# so a machine without Rust still builds PPSSPP.

set(IROH_FFI_DIR ${CMAKE_CURRENT_LIST_DIR})

# Not on Apple platforms yet: the system libraries the Rust side needs there haven't been checked.
# -DIROH_P2P_APPLE=ON to try.
if(APPLE AND NOT IROH_P2P_APPLE)
	message(STATUS "P2P tunnel: not built on Apple platforms yet (-DIROH_P2P_APPLE=ON to try)")
	return()
endif()

find_program(CARGO_EXECUTABLE cargo HINTS "$ENV{CARGO_HOME}/bin" "$ENV{USERPROFILE}/.cargo/bin" "$ENV{HOME}/.cargo/bin")
find_program(RUSTUP_EXECUTABLE rustup HINTS "$ENV{CARGO_HOME}/bin" "$ENV{USERPROFILE}/.cargo/bin" "$ENV{HOME}/.cargo/bin")
if(NOT CARGO_EXECUTABLE)
	message(WARNING "USE_IROH_P2P: cargo not found, building without the P2P tunnel. Install Rust (https://rustup.rs) or set USE_IROH_P2P=OFF.")
	return()
endif()

# The Rust target for what CMake builds.
set(IROH_RUST_TARGET "")
set(IROH_CLANG_TARGET "")
if(ANDROID)
	if(ANDROID_ABI STREQUAL "arm64-v8a")
		set(IROH_RUST_TARGET aarch64-linux-android)
		set(IROH_CLANG_TARGET aarch64-linux-android)
	elseif(ANDROID_ABI STREQUAL "armeabi-v7a")
		set(IROH_RUST_TARGET armv7-linux-androideabi)
		set(IROH_CLANG_TARGET armv7a-linux-androideabi)
	elseif(ANDROID_ABI STREQUAL "x86_64")
		set(IROH_RUST_TARGET x86_64-linux-android)
		set(IROH_CLANG_TARGET x86_64-linux-android)
	elseif(ANDROID_ABI STREQUAL "x86")
		set(IROH_RUST_TARGET i686-linux-android)
		set(IROH_CLANG_TARGET i686-linux-android)
	endif()
elseif(MSVC)
	if(CMAKE_GENERATOR_PLATFORM MATCHES "ARM64" OR CMAKE_SYSTEM_PROCESSOR MATCHES "ARM64|aarch64")
		set(IROH_RUST_TARGET aarch64-pc-windows-msvc)
	elseif(CMAKE_SIZEOF_VOID_P EQUAL 8)
		set(IROH_RUST_TARGET x86_64-pc-windows-msvc)
	else()
		set(IROH_RUST_TARGET i686-pc-windows-msvc)
	endif()
elseif(IOS)
	set(IROH_RUST_TARGET aarch64-apple-ios)
elseif(APPLE)
	if(CMAKE_OSX_ARCHITECTURES MATCHES "x86_64" OR (NOT CMAKE_OSX_ARCHITECTURES AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64"))
		set(IROH_RUST_TARGET x86_64-apple-darwin)
	else()
		set(IROH_RUST_TARGET aarch64-apple-darwin)
	endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT CMAKE_CROSSCOMPILING)
	if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
		set(IROH_RUST_TARGET x86_64-unknown-linux-gnu)
	elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
		set(IROH_RUST_TARGET aarch64-unknown-linux-gnu)
	endif()
endif()
if(NOT IROH_RUST_TARGET)
	message(WARNING "USE_IROH_P2P: no Rust target known for this platform, building without the P2P tunnel.")
	return()
endif()

if(RUSTUP_EXECUTABLE)
	execute_process(COMMAND ${RUSTUP_EXECUTABLE} target list --installed OUTPUT_VARIABLE IROH_INSTALLED_TARGETS ERROR_QUIET)
	if(NOT IROH_INSTALLED_TARGETS MATCHES "${IROH_RUST_TARGET}")
		message(WARNING "USE_IROH_P2P: Rust target ${IROH_RUST_TARGET} isn't installed (rustup target add ${IROH_RUST_TARGET}), building without the P2P tunnel.")
		return()
	endif()
endif()

set(IROH_TARGET_DIR ${CMAKE_BINARY_DIR}/iroh-ppsspp-ffi)
if(MSVC)
	set(IROH_LIB ${IROH_TARGET_DIR}/${IROH_RUST_TARGET}/release/iroh_ppsspp.lib)
else()
	set(IROH_LIB ${IROH_TARGET_DIR}/${IROH_RUST_TARGET}/release/libiroh_ppsspp.a)
endif()

set(IROH_ENV "")
if(MSVC)
	# Rust's C runtime has to match the rest of the build's: static (/MT) or DLL (/MD, CMake's default).
	if(CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "DLL" OR NOT CMAKE_MSVC_RUNTIME_LIBRARY)
		list(APPEND IROH_ENV "RUSTFLAGS=-C target-feature=-crt-static")
	else()
		list(APPEND IROH_ENV "RUSTFLAGS=-C target-feature=+crt-static")
	endif()
elseif(ANDROID)
	# The NDK's clang for the target and API level: for the C code in the dependencies (ring), and as
	# the linker cargo asks for even for a static library.
	string(REPLACE "-" "_" IROH_TARGET_UNDERSCORE ${IROH_RUST_TARGET})
	string(TOUPPER ${IROH_TARGET_UNDERSCORE} IROH_TARGET_UPPER)
	set(IROH_NDK_CLANG ${ANDROID_TOOLCHAIN_ROOT}/bin/${IROH_CLANG_TARGET}${ANDROID_PLATFORM_LEVEL}-clang)
	if(CMAKE_HOST_WIN32)
		set(IROH_NDK_CLANG ${IROH_NDK_CLANG}.cmd)
	endif()
	list(APPEND IROH_ENV
		"CC_${IROH_TARGET_UNDERSCORE}=${IROH_NDK_CLANG}"
		"CFLAGS_${IROH_TARGET_UNDERSCORE}=-fPIC"
		"AR_${IROH_TARGET_UNDERSCORE}=${CMAKE_AR}"
		"CARGO_TARGET_${IROH_TARGET_UPPER}_LINKER=${IROH_NDK_CLANG}")
endif()

file(GLOB IROH_SOURCES ${IROH_FFI_DIR}/src/*.rs)
add_custom_command(
	OUTPUT ${IROH_LIB}
	COMMAND ${CMAKE_COMMAND} -E env ${IROH_ENV}
		${CARGO_EXECUTABLE} build --release --locked --target ${IROH_RUST_TARGET} --target-dir ${IROH_TARGET_DIR}
	WORKING_DIRECTORY ${IROH_FFI_DIR}
	DEPENDS ${IROH_SOURCES} ${IROH_FFI_DIR}/Cargo.toml ${IROH_FFI_DIR}/Cargo.lock
	COMMENT "Building iroh-ppsspp-ffi (Rust, ${IROH_RUST_TARGET})"
	USES_TERMINAL
	VERBATIM
)
add_custom_target(iroh_ppsspp_build DEPENDS ${IROH_LIB})

add_library(iroh_ppsspp STATIC IMPORTED GLOBAL)
set_target_properties(iroh_ppsspp PROPERTIES
	IMPORTED_LOCATION ${IROH_LIB}
	INTERFACE_INCLUDE_DIRECTORIES ${IROH_FFI_DIR}/include)
add_dependencies(iroh_ppsspp iroh_ppsspp_build)

# What the Rust standard library and iroh's dependencies need from the system
# (cargo rustc --release -- --print native-static-libs).
if(WIN32)
	set(IROH_SYSTEM_LIBS ws2_32 userenv bcrypt ntdll crypt32 secur32 iphlpapi advapi32 kernel32 dbghelp synchronization legacy_stdio_definitions)
elseif(ANDROID)
	set(IROH_SYSTEM_LIBS log dl m)
elseif(APPLE)
	set(IROH_SYSTEM_LIBS "-framework CoreFoundation" "-framework Security" "-framework SystemConfiguration" iconv resolv)
else()
	set(IROH_SYSTEM_LIBS pthread dl m rt util)
endif()
set_property(TARGET iroh_ppsspp PROPERTY INTERFACE_LINK_LIBRARIES ${IROH_SYSTEM_LIBS})

set(PPSSPP_IROH_P2P ON CACHE INTERNAL "")
message(STATUS "P2P tunnel: iroh-ppsspp-ffi for ${IROH_RUST_TARGET}")
