cmake_minimum_required(VERSION 3.28)

project (iamfdec)

message(STATUS "+++++++++++iamfdec+++++++++++++")

option(SUPPORT_VERIFIER "Output vlogging file" OFF)

if(NOT MSVC)
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Werror=unused-variable")
endif()

set(LIB_DIR                   "${CMAKE_INSTALL_PREFIX}/lib")
set(IAMF_INCLUDE_DIR          "${CMAKE_INSTALL_PREFIX}/include/iamf")
set(EXTERNAL_WAV_INCLUDE_DIR  "../../../dep_external/include/wav")

if(SUPPORT_VERIFIER)
  message(STATUS "Output vlogging file")
  add_definitions(-DSUPPORT_VERIFIER=1)
endif()


include_directories(
    include
    ${CMAKE_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/src/iamf_dec
    ${IAMF_INCLUDE_DIR}
    ${EXTERNAL_WAV_INCLUDE_DIR}
)

link_directories(
  ${LIB_DIR}
)

file(GLOB_RECURSE sources  CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.c"
)

# The MP4 demux components are shared by both executables: keep the tool
# mains out of the shared source list (each executable has exactly one).
list(FILTER sources EXCLUDE REGEX "src/test_iamfdec\\.c")
list(FILTER sources EXCLUDE REGEX "src/test_iamfes\\.c")

add_executable (iamfdec ${sources} src/test_iamfdec.c)
add_executable (iamfes ${sources} src/test_iamfes.c)

target_link_libraries (iamfdec iamf)
target_link_libraries (iamfes iamf)
if(NOT MSVC)
    target_link_libraries (iamfdec m)
    target_link_libraries (iamfes m)
endif()
