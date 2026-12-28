# SPDX-License-Identifier: GPL-3.0-or-later
# Keep page generation independent during a provider upgrade. An existing
# qualified catalog can continue to supply overlays and precise miss paths.
set(WIILLR_FUNCTION_SOURCE_DIR "${WIILLR_POWERPC_SOURCE_DIR}" CACHE PATH "PowerPC function provider")
if(NOT WIILLR_DISC_THREAD_SAVE OR NOT WIILLR_DISC_THREAD_RFI OR
   NOT _disc_boot MATCHES "^title/([0-9a-f]+)/([0-9a-f]+)/content/main[.]dol$")
  message(FATAL_ERROR "Native SDK bindings need a disc identity and both verified thread sites")
endif()
set(_dol "${WIILLR_RELEASE_INPUTS}/original-${CMAKE_MATCH_1}${CMAKE_MATCH_2}.dol")
file(SHA256 "${_dol}" _source)
if(NOT _source STREQUAL _disc_dol_sha256)
  message(FATAL_ERROR "Original disc program does not match the compiled title")
endif()
set(_provider "${WIILLR_FUNCTION_SOURCE_DIR}")
if(NOT WIILLR_DEVELOPMENT AND NOT _provider STREQUAL WIILLR_POWERPC_SOURCE_DIR)
  message(FATAL_ERROR "Player catalog and page ABI must use the same pinned provider")
endif()
set(WIILLR_NATIVE_FUNCTIONS ON CACHE INTERNAL "Bound shared native function catalog")
set(_output "${CMAKE_CURRENT_BINARY_DIR}/dol-functions")
set(_generator "${_output}/emitter")
set(_tool "${_generator}/dolrecomp${CMAKE_EXECUTABLE_SUFFIX}")
function(_generate)
  execute_process(COMMAND ${ARGV} COMMAND_ERROR_IS_FATAL ANY)
endfunction()
_generate("${CMAKE_COMMAND}" -G "${CMAKE_GENERATOR}" -S "${_provider}" -B "${_generator}"
          "-DCMAKE_BUILD_TYPE=Release" "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}")
_generate("${CMAKE_COMMAND}" --build "${_generator}" --config Release --target dolrecomp)
file(SHA256 "${_tool}" _emitter)
set(_stamp "${_output}/identity")
set(_identity "${_source}-${_emitter}-${WIILLR_DISC_THREAD_SAVE}-${WIILLR_DISC_THREAD_RFI}")
if(EXISTS "${_stamp}")
  file(READ "${_stamp}" _old_identity)
endif()
if(NOT _old_identity STREQUAL _identity OR NOT EXISTS "${_output}/native_sources.cmake")
  # A provider change may affect only the module emitter. Leave
  # identical DOL translation units untouched for incremental builds.
  file(MAKE_DIRECTORY "${_output}/stage")
  _generate("${_tool}" discover-functions "${_dol}" "${_output}/symbols.txt")
  _generate("${_tool}" function-native "${_dol}" "${_output}/symbols.txt" "${_output}/stage"
            --guarded-addresses 0 0 0 0 0 0 ${WIILLR_DISC_THREAD_SAVE} ${WIILLR_DISC_THREAD_RFI})
  file(GLOB _generated "${_output}/stage/native_*.c" "${_output}/stage/native_sources.cmake")
  foreach(_file IN LISTS _generated)
    get_filename_component(_name "${_file}" NAME)
    file(COPY_FILE "${_file}" "${_output}/${_name}" ONLY_IF_DIFFERENT)
    file(REMOVE "${_file}")
  endforeach()
  file(WRITE "${_stamp}" "${_identity}")
endif()
include("${_output}/native_sources.cmake")
if(NOT DR_NATIVE_FUNCTION_ABI EQUAL 9 OR DR_NATIVE_INSTRUCTION_STATE OR NOT DR_NATIVE_GUARDED_ADDRESSES)
  message(FATAL_ERROR "Expected a guarded native catalog with full SDK callbacks")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_dol}"
  "${_provider}/src/backend/native_function_register_flow.inc"
  "${_provider}/src/app/native_function.c" "${_provider}/src/backend/native_function_emit.c"
  "${_provider}/src/backend/native_function_stack_emit.inc" "${_provider}/src/backend/native_function_fp_emit.inc")
if(WIILLR_DISC_RSO_PRODUCT)
  set(_rso "${CMAKE_CURRENT_SOURCE_DIR}/tools/rso_functions.py")
  set(_modules "${_output}/rso")
  file(SHA256 "${WIILLR_DISC_RSO_PRODUCT}" _profile)
  file(SHA256 "${_rso}" _adapter)
  set(_module_id "${_identity}-${_profile}-${_adapter}")
  if(EXISTS "${_modules}/identity")
    file(READ "${_modules}/identity" _old_module_id)
  endif()
  if(NOT _module_id STREQUAL _old_module_id OR NOT EXISTS "${_modules}/rso.cmake")
    _generate("${Python3_EXECUTABLE}" -B "${_rso}" "${WIILLR_DISC_RSO_PRODUCT}"
      "${WIILLR_RELEASE_INPUTS}" "${_tool}" "${_modules}" "${_output}/symbols.txt")
    file(WRITE "${_modules}/identity" "${_module_id}")
  endif()
  include("${_modules}/rso.cmake")
  if(WIILLR_DEVELOPMENT)
    set_property(SOURCE ${DR_NATIVE_REL_SOURCES} APPEND PROPERTY COMPILE_DEFINITIONS DR_NATIVE_TRACE_MODULES=1)
  endif()
  list(APPEND DR_NATIVE_SOURCES ${DR_NATIVE_REL_SOURCES})
  set_property(SOURCE src/native.c APPEND PROPERTY COMPILE_DEFINITIONS
    "WIILLR_RSO_CATALOG=\"${_modules}/rso.inc\"")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_rso}"
    "${WIILLR_DISC_RSO_PRODUCT}" "${_provider}/src/app/native_function_rel.c")
endif()
add_library(wii_dol_functions STATIC ${DR_NATIVE_SOURCES}
  "${_provider}/src/backend/native_function_memory.c" "${WIILLR_CORE_SOURCE_DIR}/src/native_fiber.cpp")
target_include_directories(wii_dol_functions PRIVATE "${_provider}/src" "${WIILLR_CORE_SOURCE_DIR}/include")
target_compile_features(wii_dol_functions PRIVATE c_std_11 cxx_std_20)
# The core's two-bank code barrier has no read consumers. Protected
# backing and device callbacks still observe actual loads. The native
# binding asserts the provider contract for this specialization.
target_compile_definitions(wii_dol_functions PUBLIC DR_NATIVE_GUARDED_ADDRESSES=1
  DR_NATIVE_WRITE_ONLY_MASK=3u DR_NATIVE_STORE_MAP_ONLY=1 DR_NATIVE_RAM_VIEW=1
  DR_NATIVE_PRIVATE_GATHER_ADMISSION=1
  DR_NATIVE_STACK_SPANS=1 DR_NATIVE_LINEAR_MEM1=1 DR_NATIVE_DIRECT_PAGE_VALUE=1u)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(wii_dol_functions PRIVATE -ffp-contract=off -fexceptions)
endif()
find_package(Threads REQUIRED)
target_link_libraries(wii_dol_functions PUBLIC Threads::Threads)
if(WIILLR_DISC_JUT_PROFILE)
  set_property(SOURCE src/native.c APPEND PROPERTY COMPILE_DEFINITIONS
    "WIILLR_JUT_PROFILE=\"${WIILLR_DISC_JUT_PROFILE}\"")
endif()
foreach(_target wiillr-native wiillr-native-discover)
  target_compile_definitions(${_target} PRIVATE WIILLR_FUNCTIONS=1
    "WIILLR_FUNCTION_ABI=\"${_provider}/src/backend/native_function_abi.h\"")
  if(WIILLR_DISC_TASK_POLL)
    list(JOIN WIILLR_DISC_TASK_POLL "," _task_poll)
    target_compile_definitions(${_target} PRIVATE "WIILLR_TASK_POLL_DATA=${_task_poll}")
  endif()
  if(WIILLR_DISC_FRAME_WAIT AND WIILLR_DISC_FRAME_WAIT_CODE)
    list(JOIN WIILLR_DISC_FRAME_WAIT "," _wait)
    list(JOIN WIILLR_DISC_FRAME_WAIT_CODE "," _wait_code)
    target_compile_definitions(${_target} PRIVATE
      "WIILLR_FRAME_WAIT_DATA=${_wait}" "WIILLR_FRAME_WAIT_CODE=${_wait_code}")
  endif()
  target_link_libraries(${_target} PRIVATE wii_dol_functions)
endforeach()
