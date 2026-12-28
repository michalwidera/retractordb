cmake_minimum_required(VERSION 3.20...4.4 FATAL_ERROR)

project(rdb LANGUAGES CXX)

add_subdirectory(.antlr)

file(GLOB_RECURSE BUILDRDB_CC "*.cc")

add_library(${PROJECT_NAME} STATIC ${BUILDRDB_CC})

message(STATUS "setup descgrammar in PROJECT_SOURCE_DIR=" ${PROJECT_SOURCE_DIR})

add_custom_target(
  descgrammar
  COMMAND
    ${javaPath}/java -classpath ${antlr4Path}/res/antlr-complete.jar
    org.antlr.v4.Tool -o ${PROJECT_SOURCE_DIR}/.antlr -lib
    ${PROJECT_SOURCE_DIR}/.antlr -encoding UTF-8 -Dlanguage=Cpp -listener
    DESC.g4
  WORKING_DIRECTORY ${PROJECT_SOURCE_DIR}
  SOURCES ${PROJECT_SOURCE_DIR}/DESC.g4)

target_include_directories(
  ${PROJECT_NAME} #
  PRIVATE #
          ${Boost_INCLUDE_DIR} #
          ${spdlog_INCLUDE_DIR} #
          ${fmt_INCLUDE_DIR} #
          ${magic_enum_INCLUDE_DIR})

# Parser deskryptora (.antlr) jest zaleznoscia tej biblioteki od zawsze
# (DESCParser.cc); zadeklarowana wraz z rdbembed (faza 3), bo od kiedy retractor
# deklaruje rdb, CMake powtarza librdb.a na linii konsolidacji i musi wiedziec,
# ze libdescparser.a stoi ZA nim.
target_link_libraries(${PROJECT_NAME} PUBLIC descparser antlr4_static)

# PUBLIC, bo testy jednostkowe sprawdzaja zachowanie wlasciwe dla tego buildu.
target_compile_definitions(
  ${PROJECT_NAME}
  PUBLIC RDB_MEMORY_INDEX_IN_RAM=$<BOOL:${RDB_MEMORY_INDEX_IN_RAM}>
         RDB_HOST_INPUT=$<BOOL:${RDB_HOST_INPUT}>)

# Rdzen bez wyjatkow (RDB_NOEXCEPT_CHECK, korzen CMakeLists.txt) z dwiema
# wyspami. DESCParser.cc steruje parserem ANTLR, ktory przerywa parsowanie
# wyjatkiem, i sam lapie go na granicy: parserDESCString() zwraca status.
# stackTrace.cc opakowuje Boost.Stacktrace, ktorego naglowki maja `throw`/`try`
# w funkcjach inline (zaplecze domyslne Boosta z Conana na macOS):
# currentStackTrace() jest noexcept i zwraca napis.
rdb_noexcept_check(${PROJECT_NAME} ISLANDS DESCParser.cc stackTrace.cc)

if(ENABLE_UNITY_BUILD)
  set_target_properties(${PROJECT_NAME} PROPERTIES UNITY_BUILD ON)
endif()

# Precompiled headers dla najczęściej dołączanych nagłówków w bibliotece rdb.
# Skraca czas ponownej kompilacji po zmianach w plikach .cc.
target_precompile_headers(
  ${PROJECT_NAME}
  PRIVATE #
  <algorithm> #
  <filesystem> #
  <memory> #
  <string> #
  <vector> #
  <spdlog/spdlog.h>)
