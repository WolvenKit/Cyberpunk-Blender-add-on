cmake_minimum_required(VERSION 3.18)
project(pxbridge LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# One extension module for one Python: pxbridge holds PhysX 3.4, the vehicle
# system and NvCloth at its top level, the garment authoring solver in
# pxbridge.garment and the material-chart service in pxbridge.geometry.
option(PXBRIDGE_ENABLE_NVCLOTH "Build pxbridge with the NvCloth bridge" ON)
option(PXBRIDGE_ENABLE_CUDA "Enable CUDA backend for NvCloth" OFF)
option(GARMENT_SOLVER_OPENMP "Parallelize independent body contacts" OFF)

set(PXBRIDGE_PYTHON_VERSION "3.13" CACHE STRING
    "Exact CPython version used by the target Blender build (3.11 or 3.13)")
set_property(CACHE PXBRIDGE_PYTHON_VERSION PROPERTY STRINGS 3.11 3.13)
if (NOT PXBRIDGE_PYTHON_VERSION STREQUAL "3.11" AND
    NOT PXBRIDGE_PYTHON_VERSION STREQUAL "3.13")
    message(FATAL_ERROR "PXBRIDGE_PYTHON_VERSION must be 3.11 or 3.13")
endif ()

find_package(Python3 ${PXBRIDGE_PYTHON_VERSION} EXACT
             COMPONENTS Development.Module OPTIONAL_COMPONENTS Interpreter REQUIRED)

message(STATUS "--- PYTHON CONFIG ---")
message(STATUS "  - Library: ${Python3_LIBRARIES}")
message(STATUS "  - Include: ${Python3_INCLUDE_DIRS}")
message(STATUS "  - Target ABI: CPython ${PXBRIDGE_PYTHON_VERSION}")

if (MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    message(STATUS "  - Forcing MSVC Runtime Library to /MT")
endif ()

# pybind11: a vendored copy, an installed CMake package, or the package
# installed into the pinned Python, in that order.
set(PYBIND11_NOPYTHON ON)
if (EXISTS "${CMAKE_CURRENT_LIST_DIR}/third_party/pybind11")
    add_subdirectory("third_party/pybind11")
elseif (EXISTS "${CMAKE_CURRENT_LIST_DIR}/extern/pybind11")
    add_subdirectory("extern/pybind11")
else ()
    find_package(pybind11 CONFIG QUIET)
    if (NOT pybind11_FOUND AND Python3_Interpreter_FOUND)
        execute_process(COMMAND "${Python3_EXECUTABLE}" -m pybind11 --cmakedir
                        OUTPUT_VARIABLE PXBRIDGE_PYBIND11_DIR OUTPUT_STRIP_TRAILING_WHITESPACE
                        RESULT_VARIABLE PXBRIDGE_PYBIND11_RESULT ERROR_QUIET)
        if (PXBRIDGE_PYBIND11_RESULT EQUAL 0)
            find_package(pybind11 CONFIG QUIET HINTS "${PXBRIDGE_PYBIND11_DIR}")
        endif ()
    endif ()
    if (NOT pybind11_FOUND)
        message(FATAL_ERROR "pybind11 not found. Install it for Python ${PXBRIDGE_PYTHON_VERSION} "
                            "(py -${PXBRIDGE_PYTHON_VERSION} -m pip install pybind11), set pybind11_DIR, "
                            "or vendor it in third_party/pybind11.")
    endif ()
endif ()

set(PXBRIDGE_OUTPUT_DIR "" CACHE PATH
    "Optional output directory for the compiled module")

if (NOT PHYSX_SDK_DIR)
    set(PHYSX_SDK_DIR "C:/repos/PhysX-3.4/PhysX_3.4")
endif ()
if (NOT PHYSX_LIB_DIR)
    set(PHYSX_LIB_DIR "${PHYSX_SDK_DIR}/Lib/vc15win64")
endif ()

file(TO_CMAKE_PATH "${PHYSX_SDK_DIR}" PHYSX_SDK_DIR)
file(TO_CMAKE_PATH "${PHYSX_LIB_DIR}" PHYSX_LIB_DIR)

get_filename_component(PXSHARED_ROOT "${PHYSX_SDK_DIR}/.." ABSOLUTE)
find_path(PHYSX_INCLUDE_DIR NAMES PxPhysicsAPI.h HINTS "${PHYSX_SDK_DIR}" PATH_SUFFIXES include Include)
find_path(PXSHARED_INCLUDE_DIR NAMES foundation/Px.h HINTS "${PXSHARED_ROOT}" PATH_SUFFIXES PxShared/include)
find_path(PHYSX_VEHICLE_INCLUDE_DIR NAMES vehicle/PxVehicleSDK.h HINTS "${PHYSX_SDK_DIR}" PATH_SUFFIXES include Include)

set(PHYSX_LIBRARIES "")
set(PHYSX_SHARED_LIB_DIR "${PXSHARED_ROOT}/PxShared/lib/vc15win64")
file(TO_CMAKE_PATH "${PHYSX_SHARED_LIB_DIR}" PHYSX_SHARED_LIB_DIR)

macro(find_physx_lib ALIAS LIB_NAME SEARCH_PATH)
    find_library(LIB_PATH_${ALIAS} NAMES ${LIB_NAME} HINTS "${SEARCH_PATH}" NO_DEFAULT_PATH)
    if (NOT LIB_PATH_${ALIAS})
        message(FATAL_ERROR "Could not find '${LIB_NAME}' in ${SEARCH_PATH}")
    endif ()
    list(APPEND PHYSX_LIBRARIES "${LIB_PATH_${ALIAS}}")
endmacro()

find_physx_lib(Foundation PxFoundation_x64 "${PHYSX_SHARED_LIB_DIR}")
find_physx_lib(PvdSDK PxPvdSDK_x64 "${PHYSX_SHARED_LIB_DIR}")
find_physx_lib(Task PxTask_x64 "${PHYSX_SHARED_LIB_DIR}")
find_physx_lib(PhysX PhysX3_x64 "${PHYSX_LIB_DIR}")
find_physx_lib(Common PhysX3Common_x64 "${PHYSX_LIB_DIR}")
find_physx_lib(Cooking PhysX3Cooking_x64 "${PHYSX_LIB_DIR}")
find_physx_lib(Extensions PhysX3Extensions "${PHYSX_LIB_DIR}")
find_physx_lib(Vehicle PhysX3Vehicle "${PHYSX_LIB_DIR}")

set(PXBRIDGE_SOURCES
    pxbridge.cpp
    pxbridge_vehicle.cpp
    cooked_data.cpp
    garment_solver.cpp
    garment_contacts.cpp
    garment_stitches.cpp
    garment_contact_audit.cpp
    garment_solver_bindings.cpp
    geometry_bindings.cpp
)

if (PXBRIDGE_ENABLE_NVCLOTH)
    if (NOT NVCLOTH_SDK_DIR)
        set(NVCLOTH_SDK_DIR "C:/Repos/NvCloth/NvCloth")
    endif ()
    if (NOT NVCLOTH_PXSHARED_DIR)
        set(NVCLOTH_PXSHARED_DIR "C:/Repos/NvCloth/PxShared")
    endif ()
    if (NOT NVCLOTH_LIB_DIR)
        if (EXISTS "${NVCLOTH_SDK_DIR}/../build/vc18win64/release")
            set(NVCLOTH_LIB_DIR "${NVCLOTH_SDK_DIR}/../build/vc18win64/release")
        else()
            set(NVCLOTH_LIB_DIR "${NVCLOTH_SDK_DIR}/lib/vc15win64")
        endif()
    endif ()
    file(TO_CMAKE_PATH "${NVCLOTH_SDK_DIR}" NVCLOTH_SDK_DIR)
    file(TO_CMAKE_PATH "${NVCLOTH_LIB_DIR}" NVCLOTH_LIB_DIR)
    file(TO_CMAKE_PATH "${NVCLOTH_PXSHARED_DIR}" NVCLOTH_PXSHARED_DIR)

    find_path(NVCLOTH_INCLUDE_DIR NAMES NvCloth/Factory.h
              HINTS "${NVCLOTH_SDK_DIR}" PATH_SUFFIXES include Include)
    find_path(NVCLOTHEXT_INCLUDE_DIR NAMES NvClothExt/ClothFabricCooker.h
              HINTS "${NVCLOTH_SDK_DIR}/extensions" "${NVCLOTH_SDK_DIR}"
              PATH_SUFFIXES include Include)
    find_path(NVCLOTH_PXSHARED_INCLUDE_DIR NAMES foundation/Px.h
              HINTS "${NVCLOTH_PXSHARED_DIR}" PATH_SUFFIXES include Include)
    find_path(NVCLOTH_PXSHARED_SRC_INCLUDE_DIR NAMES PsArray.h
              HINTS "${NVCLOTH_PXSHARED_DIR}" PATH_SUFFIXES src/foundation/include)

    if (NOT NVCLOTH_INCLUDE_DIR)
        message(FATAL_ERROR "NvCloth headers not found under ${NVCLOTH_SDK_DIR}. "
                "Set NVCLOTH_SDK_DIR or disable PXBRIDGE_ENABLE_NVCLOTH.")
    endif ()

    find_physx_lib(NvCloth NvCloth_x64 "${NVCLOTH_LIB_DIR}")
    find_library(LIB_PATH_NvClothExt NAMES NvClothExt_x64 NvClothExt
                 HINTS "${NVCLOTH_LIB_DIR}" NO_DEFAULT_PATH)
    if (LIB_PATH_NvClothExt)
        list(APPEND PHYSX_LIBRARIES "${LIB_PATH_NvClothExt}")
    else ()
        message(STATUS "  - NvClothExt static lib not found; assuming cooker lives in core NvCloth.")
    endif ()

    list(APPEND PXBRIDGE_SOURCES nvcloth_bridge.cpp)
    message(STATUS "  - NvCloth: ON")

    if (PXBRIDGE_ENABLE_CUDA)
        find_package(CUDAToolkit REQUIRED)
        message(STATUS "  - CUDA: ${CUDAToolkit_VERSION}")
    else ()
        message(STATUS "  - CUDA: OFF (CPU solver only)")
    endif ()
else ()
    message(STATUS "  - NvCloth: OFF")
endif ()

add_library(pxbridge SHARED ${PXBRIDGE_SOURCES})
target_link_libraries(pxbridge PRIVATE pybind11::headers Python3::Module)
target_compile_definitions(pxbridge PRIVATE Py_EXPORTS PXBRIDGE_PYTHON_VERSION="${PXBRIDGE_PYTHON_VERSION}")
if (WIN32)
    set_target_properties(pxbridge PROPERTIES PREFIX "" SUFFIX ".pyd")
else ()
    set_target_properties(pxbridge PROPERTIES PREFIX "" SUFFIX ".so")
endif ()
if (GARMENT_SOLVER_OPENMP)
    find_package(OpenMP REQUIRED)
    target_link_libraries(pxbridge PRIVATE OpenMP::OpenMP_CXX)
endif ()
if (PXBRIDGE_OUTPUT_DIR)
    file(TO_CMAKE_PATH "${PXBRIDGE_OUTPUT_DIR}" output)
    set_target_properties(pxbridge PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${output}" LIBRARY_OUTPUT_DIRECTORY "${output}")
    foreach (CONFIG Debug Release RelWithDebInfo MinSizeRel)
        string(TOUPPER "${CONFIG}" CONFIG_UPPER)
        set_target_properties(pxbridge PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY_${CONFIG_UPPER} "${output}"
            LIBRARY_OUTPUT_DIRECTORY_${CONFIG_UPPER} "${output}")
    endforeach ()
endif ()

target_include_directories(pxbridge PRIVATE
        "${PHYSX_INCLUDE_DIR}"
        "${PXSHARED_INCLUDE_DIR}"
        "${PHYSX_VEHICLE_INCLUDE_DIR}"
)

if (PXBRIDGE_ENABLE_NVCLOTH)
    target_compile_definitions(pxbridge PRIVATE PXBRIDGE_ENABLE_NVCLOTH=1)
    target_include_directories(pxbridge PRIVATE "${NVCLOTH_INCLUDE_DIR}")
    if (NVCLOTHEXT_INCLUDE_DIR)
        target_include_directories(pxbridge PRIVATE "${NVCLOTHEXT_INCLUDE_DIR}")
    endif ()
    if (NVCLOTH_PXSHARED_INCLUDE_DIR)
        target_include_directories(pxbridge PRIVATE "${NVCLOTH_PXSHARED_INCLUDE_DIR}")
    endif ()
    if (NVCLOTH_PXSHARED_SRC_INCLUDE_DIR)
        target_include_directories(pxbridge PRIVATE "${NVCLOTH_PXSHARED_SRC_INCLUDE_DIR}")
    endif ()
    if (PXBRIDGE_ENABLE_CUDA)
        target_compile_definitions(pxbridge PRIVATE PXBRIDGE_ENABLE_CUDA=1)
        target_link_libraries(pxbridge PRIVATE CUDA::cuda_driver)
    else ()
        target_compile_definitions(pxbridge PRIVATE PXBRIDGE_ENABLE_CUDA=0)
    endif ()
else ()
    target_compile_definitions(pxbridge PRIVATE PXBRIDGE_ENABLE_NVCLOTH=0 PXBRIDGE_ENABLE_CUDA=0)
endif ()

target_link_libraries(pxbridge PRIVATE ${PHYSX_LIBRARIES})

message(STATUS "Configuration Successful. Ready to build.")
