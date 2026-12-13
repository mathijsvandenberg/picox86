# pico_env.cmake - find the Pico SDK and its tools without manual setup.
#
# Included by CMakeLists.txt before pico_sdk_import.cmake. Whatever is already
# set wins: cmake -D options, environment variables, or the Raspberry Pi Pico
# VS Code extension block. Otherwise, in this order:
#
#   1. the extension's installs in ~/.pico-sdk (newest version of each):
#      sdk/<v>, toolchain/<v>, tools/<v>/pioasm, picotool/<v>/picotool.
#      Having the extension installed once is enough; VS Code need not run.
#   2. arm-none-eabi-gcc on the PATH, and the SDK downloaded from GitHub at
#      PICO_ENV_SDK_TAG into the build folder (git required; the SDK then
#      builds pioasm and picotool itself, which needs a host C/C++ compiler).

if(WIN32)
    file(TO_CMAKE_PATH "$ENV{USERPROFILE}" _pico_env_user)
else()
    set(_pico_env_user "$ENV{HOME}")
endif()
set(PICO_ENV_HOME "${_pico_env_user}/.pico-sdk" CACHE PATH
    "Folder where the Pico VS Code extension installs SDKs and tools")
set(PICO_ENV_SDK_TAG "2.1.1" CACHE STRING
    "pico-sdk release to download when no SDK is installed")

# Newest version-named subfolder of `dir` (natural sort; RISC-V toolchains
# skipped), or "" if there is none.
function(pico_env_newest out dir)
    set(${out} "" PARENT_SCOPE)
    if(NOT IS_DIRECTORY "${dir}")
        return()
    endif()
    file(GLOB _names RELATIVE "${dir}" "${dir}/*")
    set(_found "")
    foreach(_n IN LISTS _names)
        if(IS_DIRECTORY "${dir}/${_n}" AND _n MATCHES "^v?[0-9]" AND NOT _n MATCHES "RISCV")
            list(APPEND _found "${_n}")
        endif()
    endforeach()
    if(_found)
        list(SORT _found COMPARE NATURAL ORDER DESCENDING)
        list(GET _found 0 _best)
        set(${out} "${_best}" PARENT_SCOPE)
    endif()
endfunction()

# ---- SDK ----
if(NOT PICO_SDK_PATH AND NOT DEFINED ENV{PICO_SDK_PATH})
    pico_env_newest(_v "${PICO_ENV_HOME}/sdk")
    if(_v)
        set(PICO_SDK_PATH "${PICO_ENV_HOME}/sdk/${_v}")
        set(sdkVersion "${_v}")
        message(STATUS "pico_env: Pico SDK ${_v} from ${PICO_ENV_HOME}")
    else()
        # Shallow clone, once, shared by all build folders. Only the TinyUSB
        # submodule: the others are not needed and BTstack's file names are
        # too long for Windows.
        set(_dir "${CMAKE_CURRENT_LIST_DIR}/../.deps/pico-sdk-${PICO_ENV_SDK_TAG}")
        if(NOT EXISTS "${_dir}/pico_sdk_init.cmake")
            message(STATUS "pico_env: no Pico SDK installed; downloading pico-sdk ${PICO_ENV_SDK_TAG}")
            include(FetchContent)
            FetchContent_Declare(pico_sdk
                GIT_REPOSITORY https://github.com/raspberrypi/pico-sdk
                GIT_TAG ${PICO_ENV_SDK_TAG}
                GIT_SHALLOW TRUE
                GIT_SUBMODULES lib/tinyusb
                GIT_SUBMODULES_RECURSE FALSE
                SOURCE_DIR "${_dir}"
                SOURCE_SUBDIR none) # populate only; pico_sdk_import.cmake includes it
            FetchContent_MakeAvailable(pico_sdk)
        endif()
        get_filename_component(PICO_SDK_PATH "${_dir}" ABSOLUTE)
        message(STATUS "pico_env: Pico SDK ${PICO_ENV_SDK_TAG} from ${PICO_SDK_PATH}")
    endif()
endif()

# ---- ARM toolchain ----
if(NOT PICO_TOOLCHAIN_PATH AND NOT DEFINED ENV{PICO_TOOLCHAIN_PATH})
    find_program(_pico_env_gcc arm-none-eabi-gcc NO_CACHE)
    if(NOT _pico_env_gcc)
        pico_env_newest(_v "${PICO_ENV_HOME}/toolchain")
        if(_v)
            set(PICO_TOOLCHAIN_PATH "${PICO_ENV_HOME}/toolchain/${_v}")
            message(STATUS "pico_env: ARM toolchain ${_v} from ${PICO_ENV_HOME}")
        else()
            message(FATAL_ERROR
                "No ARM compiler found. Install the Raspberry Pi Pico VS Code extension "
                "(it puts one in ~/.pico-sdk), or put arm-none-eabi-gcc on the PATH, "
                "or pass -DPICO_TOOLCHAIN_PATH=<folder>.")
        endif()
    endif()
endif()

# ---- prebuilt pioasm and picotool (saves building them with a host compiler) ----
if(NOT pioasm_DIR)
    set(_v "${sdkVersion}")
    if(NOT _v OR NOT EXISTS "${PICO_ENV_HOME}/tools/${_v}/pioasm")
        pico_env_newest(_v "${PICO_ENV_HOME}/tools")
    endif()
    if(_v AND EXISTS "${PICO_ENV_HOME}/tools/${_v}/pioasm")
        set(pioasm_DIR "${PICO_ENV_HOME}/tools/${_v}/pioasm")
    endif()
endif()
if(NOT picotool_DIR)
    set(_v "${sdkVersion}")   # the SDK insists on its own picotool version
    if(NOT _v OR NOT EXISTS "${PICO_ENV_HOME}/picotool/${_v}/picotool")
        pico_env_newest(_v "${PICO_ENV_HOME}/picotool")
    endif()
    if(_v AND EXISTS "${PICO_ENV_HOME}/picotool/${_v}/picotool")
        set(picotool_DIR "${PICO_ENV_HOME}/picotool/${_v}/picotool")
    endif()
endif()
