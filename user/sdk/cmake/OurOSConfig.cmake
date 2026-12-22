if(TARGET OurOS::Native)
    return()
endif()
get_filename_component(_ouros_sdk "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Generic" OR
   NOT OUROS_TARGET MATCHES "^(aarch64|riscv64|x86_64)$" OR
   NOT CMAKE_SYSTEM_PROCESSOR STREQUAL OUROS_TARGET)
    message(FATAL_ERROR "Configure with the SDK's OurOSToolchain.cmake before finding OurOS.")
endif()
set(_ouros_arch "${_ouros_sdk}/targets/${OUROS_TARGET}")
if(NOT EXISTS "${_ouros_arch}/libuos.a")
    message(FATAL_ERROR "SDK target ${OUROS_TARGET} is missing")
endif()
add_library(OurOS::Native INTERFACE IMPORTED GLOBAL)
target_include_directories(OurOS::Native INTERFACE "${_ouros_sdk}/include")
target_compile_definitions(OurOS::Native INTERFACE __OUROS__=1)
target_compile_features(OurOS::Native INTERFACE c_std_11)
target_compile_options(OurOS::Native INTERFACE
    -ffreestanding -fno-builtin -fno-pic -fno-pie -fno-stack-protector
    -ffunction-sections -fdata-sections $<$<COMPILE_LANGUAGE:C>:-Werror=implicit-function-declaration>)
target_compile_options(OurOS::Native INTERFACE
    "$<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions;-fno-rtti;-fno-threadsafe-statics;-fno-use-cxa-atexit>")
target_link_options(OurOS::Native INTERFACE -nostdlib
    "LINKER:--gc-sections" "LINKER:--build-id=none" "LINKER:-z,max-page-size=4096"
    "LINKER:-u,_start" "LINKER:-T,${_ouros_arch}/user.ld")
if(OUROS_TARGET STREQUAL "aarch64")
    if(NOT CMAKE_C_COMPILER_ID STREQUAL "GNU")
        message(FATAL_ERROR "AArch64 SDK requires Arm GNU gcc and libgcc")
    endif()
    target_compile_options(OurOS::Native INTERFACE -mcpu=cortex-a53)
    target_link_libraries(OurOS::Native INTERFACE "${_ouros_arch}/crt0.o" "${_ouros_arch}/libuos.a" gcc)
else()
    if(NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")
        message(FATAL_ERROR "${OUROS_TARGET} SDK requires Clang and LLD")
    endif()
    target_link_options(OurOS::Native INTERFACE -fuse-ld=lld)
    if(OUROS_TARGET STREQUAL "riscv64")
        target_compile_options(OurOS::Native INTERFACE
            -march=rv64gc -mabi=lp64 -mcmodel=medany -mno-relax -msmall-data-limit=0)
        target_link_options(OurOS::Native INTERFACE -march=rv64gc -mabi=lp64 -mno-relax)
    else()
        target_compile_options(OurOS::Native INTERFACE -mcmodel=large -mno-red-zone)
    endif()
    target_link_libraries(OurOS::Native INTERFACE "${_ouros_arch}/libuos.a")
endif()

add_library(OurOS::POSIX INTERFACE IMPORTED GLOBAL)
target_include_directories(OurOS::POSIX INTERFACE "${_ouros_sdk}/include/posix")
target_link_options(OurOS::POSIX INTERFACE "LINKER:-u,app_main")
target_link_libraries(OurOS::POSIX INTERFACE "${_ouros_arch}/libposix.a" OurOS::Native)

add_library(OurOS::Shared INTERFACE IMPORTED GLOBAL)
target_include_directories(OurOS::Shared INTERFACE "${_ouros_sdk}/include")
target_compile_definitions(OurOS::Shared INTERFACE __OUROS__=1)
target_compile_features(OurOS::Shared INTERFACE c_std_11)
target_compile_options(OurOS::Shared INTERFACE -ffreestanding -fno-builtin -fPIC -fno-stack-protector
    -ffunction-sections -fdata-sections $<$<COMPILE_LANGUAGE:C>:-Werror=implicit-function-declaration>)
target_compile_options(OurOS::Shared INTERFACE
    "$<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions;-fno-rtti;-fno-threadsafe-statics;-fno-use-cxa-atexit>")
target_link_options(OurOS::Shared INTERFACE -nostdlib "LINKER:--gc-sections" "LINKER:--build-id=none"
    "LINKER:--hash-style=sysv" "LINKER:-z,max-page-size=4096" "LINKER:-u,_start"
    "LINKER:-T,${_ouros_arch}/user-dynamic.ld")
set_property(TARGET OurOS::Shared PROPERTY INTERFACE_LINK_DEPENDS "${_ouros_arch}/user-dynamic.ld")
if(OUROS_TARGET STREQUAL "aarch64")
    target_compile_options(OurOS::Shared INTERFACE -mcpu=cortex-a53)
    target_link_options(OurOS::Shared INTERFACE -pie "LINKER:--dynamic-linker=/boot/LD-OUROS.SO" "LINKER:-z,now")
    target_link_libraries(OurOS::Shared INTERFACE "${_ouros_arch}/start-dynamic.o" "${_ouros_arch}/LIBC.SO" gcc)
else()
    target_link_options(OurOS::Shared INTERFACE -fuse-ld=lld
        "LINKER:-pie,--no-dynamic-linker,-Bdynamic,-z,norelro")
    if(OUROS_TARGET STREQUAL "riscv64")
        target_compile_options(OurOS::Shared INTERFACE
            -march=rv64gc -mabi=lp64 -mcmodel=medany -mno-relax -msmall-data-limit=0)
        target_link_options(OurOS::Shared INTERFACE -march=rv64gc -mabi=lp64 -mno-relax)
    else()
        target_compile_options(OurOS::Shared INTERFACE -mno-red-zone)
    endif()
    target_link_libraries(OurOS::Shared INTERFACE "${_ouros_arch}/crt0.o" "${_ouros_arch}/libuos.so")
endif()

function(ouros_add_executable target)
    add_executable(${target} ${ARGN})
    target_link_libraries(${target} PRIVATE OurOS::Native)
    set_target_properties(${target} PROPERTIES SUFFIX ".ELF" LINK_DEPENDS "${_ouros_arch}/user.ld")
endfunction()
