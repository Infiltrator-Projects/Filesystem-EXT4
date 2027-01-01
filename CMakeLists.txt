cmake_minimum_required(VERSION 3.20)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" EXT4_PACKAGE_VERSION LIMIT_COUNT 1)
if(NOT EXT4_PACKAGE_VERSION MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
  message(FATAL_ERROR "Invalid EXT4 release VERSION")
endif()
project(FilesystemEXT VERSION "${EXT4_PACKAGE_VERSION}" LANGUAGES C)
include(CTest)
include(FetchContent)
find_package(OpenSSL REQUIRED)
find_package(SQLite3 REQUIRED)
find_package(Threads REQUIRED)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(INFILTRATR_COMMON_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(INFILTRATR_COMMON_BUILD_SHARED OFF CACHE BOOL "" FORCE)
FetchContent_Declare(infiltratr_common
 GIT_REPOSITORY https://github.com/Infiltrator-Projects/Libraries.git
 GIT_TAG 2ae380271b60df3b68f12fec36ec495ef4c0abb9)
FetchContent_MakeAvailable(infiltratr_common)
# The embedded Common SDK is linked, not installed with filesystem runtime modules.
set_property(DIRECTORY "${infiltratr_common_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/version.h" "#define LD_VERSION \"${PROJECT_VERSION}\"\n")
set(EXT_SRC "${CMAKE_CURRENT_SOURCE_DIR}/migration/defragmenter/native")
set_source_files_properties("${EXT_SRC}/ext_worker.c" PROPERTIES
 COMPILE_DEFINITIONS "main=ifs_ext_worker_main")
set_source_files_properties("${EXT_SRC}/ext_metadata_worker.c" PROPERTIES
 COMPILE_DEFINITIONS "main=ifs_ext_metadata_main")
add_library(ext-core OBJECT EXCLUDE_FROM_ALL
 "${EXT_SRC}/ext_disk.c"
 "${EXT_SRC}/ext_common.c"
 "${EXT_SRC}/ext_catalog.c"
 "${EXT_SRC}/ext_plan.c"
 "${EXT_SRC}/ext_workspace.c"
 "${EXT_SRC}/ext_worker.c"
 "${EXT_SRC}/ext_metadata_worker.c"
 "${CMAKE_CURRENT_SOURCE_DIR}/native/filesystems/ext4/core/ext4_core.c"
 fixtures/ext_codec.c module/ext_fixture_bridge.c)
target_include_directories(ext-core PRIVATE "${EXT_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/include" "${CMAKE_CURRENT_SOURCE_DIR}/compat"
 "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_definitions(ext-core PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
target_compile_options(ext-core PRIVATE -Wall -Wextra -Wpedantic -Werror)
target_link_libraries(ext-core PUBLIC InfiltratrCommon::Common OpenSSL::Crypto SQLite::SQLite3 Threads::Threads)
# EXT2 and EXT3 now have source-owned independent test builds.
# Never build those variants out of the EXT4 repository.
foreach(kind IN ITEMS ext4)
 string(TOUPPER "${kind}" module_name)
 # Production ABI is only Common V2; the old Defragmenter CLI/host workers
 # are NOT linked into EXT4.so. This provider owns one portable format core
 # used unchanged by Boot and the operating system.
 add_library(ext-${kind}-driver SHARED
  native/filesystems/ext4/core/ext4_core.c
  module/firmware/ext4.c)
 set_target_properties(ext-${kind}-driver PROPERTIES PREFIX "" OUTPUT_NAME "${module_name}" SUFFIX ".so"
  C_VISIBILITY_PRESET hidden)
 target_compile_definitions(ext-${kind}-driver PRIVATE
  _GNU_SOURCE _FILE_OFFSET_BITS=64 IFS_EXT4_HOSTED_BUILD=1 IFS_EXT_FORMAT_ID="${kind}")
 target_compile_options(ext-${kind}-driver PRIVATE -Wall -Wextra -Wpedantic -Werror)
 target_link_options(ext-${kind}-driver PRIVATE -Wl,-z,defs
  "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/module/v2-only.map")
 set_property(TARGET ext-${kind}-driver APPEND PROPERTY LINK_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/module/v2-only.map")
 target_include_directories(ext-${kind}-driver PRIVATE
  "${EXT_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/include" "${CMAKE_CURRENT_SOURCE_DIR}/compat"
  "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_BINARY_DIR}"
  "${infiltratr_common_SOURCE_DIR}/include")
 # One standalone Common V2 ELF. Boot supplies a read-only host at run time.
 target_sources(ext-${kind}-driver PRIVATE module/standalone.c)
 set_source_files_properties(module/standalone.c PROPERTIES COMPILE_OPTIONS "-fno-lto")
 set_target_properties(ext-${kind}-driver PROPERTIES NO_SONAME TRUE)
 target_include_directories(ext-${kind}-driver PRIVATE "${infiltratr_common_SOURCE_DIR}/include")
 target_compile_options(ext-${kind}-driver PRIVATE -ffunction-sections -fdata-sections -fvisibility=hidden
   -ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns -mno-red-zone -mgeneral-regs-only -fcf-protection=none -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)
 target_link_options(ext-${kind}-driver PRIVATE
   -ffreestanding -fno-builtin -fno-stack-protector -fno-tree-loop-distribute-patterns -mno-red-zone -mgeneral-regs-only -fcf-protection=none -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0
   -nostdlib -Wl,-Bsymbolic,-z,defs,-z,noexecstack,-z,relro,-z,now,-z,nopack-relative-relocs,-z,max-page-size=4096 -Wl,--gc-sections)
 add_custom_command(TARGET ext-${kind}-driver POST_BUILD
   COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/check-single-driver.sh" "$<TARGET_FILE:ext-${kind}-driver>"
   VERBATIM)
 if(BUILD_TESTING)
  add_executable(ext-${kind}-module-test tests/test_module.c)
  target_compile_definitions(ext-${kind}-module-test PRIVATE IFS_EXT_FORMAT_ID="${kind}")
  target_include_directories(ext-${kind}-module-test PRIVATE "${infiltratr_common_SOURCE_DIR}/include")
  target_link_libraries(ext-${kind}-module-test PRIVATE ext-${kind}-driver InfiltratrCommon::Common)
  add_test(NAME ext-${kind}-module-contract COMMAND ext-${kind}-module-test)
  add_executable(ext4-native-format-test tests/test_ext4_format.c)
  target_link_libraries(ext4-native-format-test PRIVATE ext-${kind}-driver InfiltratrCommon::Common)
  target_compile_options(ext4-native-format-test PRIVATE -Wall -Wextra -Wpedantic -Werror)
  add_test(NAME ext4-native-format COMMAND ext4-native-format-test)
  find_program(EXT4_E2FSCK NAMES e2fsck)
  if(EXT4_E2FSCK)
    add_test(NAME ext4-native-format-independent-oracle
      COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/ext4_format_oracle.sh"
              "$<TARGET_FILE:ext4-native-format-test>" "${EXT4_E2FSCK}")
  endif()
  add_executable(ext4-v2-probe-test tests/test_ext_v2_probe.c)
  target_include_directories(ext4-v2-probe-test PRIVATE "${infiltratr_common_SOURCE_DIR}/include")
  target_link_libraries(ext4-v2-probe-test PRIVATE ext-${kind}-driver InfiltratrCommon::Common)
  target_compile_options(ext4-v2-probe-test PRIVATE -Wall -Wextra -Wpedantic -Werror)
  add_test(NAME ext4-common-v2-probe COMMAND ext4-v2-probe-test)
  # Real ext4 images, file reads, directory enumeration, independent mounts
  # and 4-KiB logical sector transport must pass through the released SO.
  add_executable(ext4-v2-namespace-test tests/test_ext4_namespace.c)
  target_include_directories(ext4-v2-namespace-test PRIVATE
    "${infiltratr_common_SOURCE_DIR}/include")
  target_link_libraries(ext4-v2-namespace-test PRIVATE
    ext-${kind}-driver InfiltratrCommon::Common ${CMAKE_DL_LIBS})
  target_compile_options(ext4-v2-namespace-test PRIVATE
    -Wall -Wextra -Wpedantic -Werror)
  add_test(NAME ext4-v2-real-namespace
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/ext4_real_namespace.sh"
            "$<TARGET_FILE:ext4-v2-namespace-test>" "$<TARGET_FILE:ext-${kind}-driver>")
  add_test(NAME ext4-source-identical-boot-elf
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_firmware_v2.sh"
            "$<TARGET_FILE:ext-${kind}-driver>" "$<TARGET_FILE:ext-${kind}-driver>")
  add_test(NAME ext4-v2-only-dynamic-export
    COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_v2_exports.sh" "$<TARGET_FILE:ext-${kind}-driver>")
  # Keep real-media and historical regressions in CI; only the production
  # descriptor, in-memory probe and ELF contract train/check native installs.
  set_tests_properties(ext-${kind}-module-contract ext4-common-v2-probe
    ext4-source-identical-boot-elf ext4-v2-only-dynamic-export
    PROPERTIES LABELS "install-smoke" TIMEOUT 30)
 endif()
 # EXT4 owns only this format's module and documentation.
 if(kind STREQUAL "ext4")
  install(FILES "$<TARGET_FILE:ext-${kind}-driver>" DESTINATION /System/Libraries/Filesystems RENAME "ext4.so")
  install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/docs/EXT4.pdf"
          DESTINATION /System/Resources/Manuals/Filesystems RENAME "ext4.pdf")
 endif()
endforeach()

# The bitmap/descriptor cache regression came from Defragmenter, but the
# private EXT disk implementation and its native unit tests live here.
if(BUILD_TESTING)
 # Retain historical worker regressions in test-only binaries. They are
 # deliberately absent from all independent EXT4.so install/release payloads.
 add_library(ext-legacy-test-support SHARED
  $<TARGET_OBJECTS:ext-core>
  compat/legacy_services.c compat/runtime_alloc.c module/ext_module.c)
 target_compile_definitions(ext-legacy-test-support PRIVATE
  _GNU_SOURCE _FILE_OFFSET_BITS=64 IFS_EXT_FORMAT_ID="ext4")
 target_include_directories(ext-legacy-test-support PRIVATE
  "${EXT_SRC}" "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat"
  "${CMAKE_CURRENT_BINARY_DIR}")
 target_link_libraries(ext-legacy-test-support PRIVATE
  InfiltratrCommon::Common OpenSSL::Crypto SQLite::SQLite3 Threads::Threads)
 add_test(NAME ext4-production-provider-boundary
  COMMAND sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/check_production_boundary.sh"
          "$<TARGET_FILE:ext-ext4-driver>")
 add_library(ext-test-host STATIC tests/test_host_services.c)
 target_include_directories(ext-test-host PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/compat")
 target_compile_definitions(ext-test-host PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
 target_compile_options(ext-test-host PRIVATE -Wall -Wextra -Wpedantic -Werror)
 target_link_libraries(ext-test-host PUBLIC ext-legacy-test-support)
 add_executable(ext-bitmap-cache-test tests/test_ext_bitmap_cache.c)
 target_include_directories(ext-bitmap-cache-test PRIVATE
   "${CMAKE_CURRENT_SOURCE_DIR}/migration/defragmenter/native" "${CMAKE_CURRENT_SOURCE_DIR}/compat" "${CMAKE_CURRENT_SOURCE_DIR}/tests")
 target_compile_definitions(ext-bitmap-cache-test PRIVATE _GNU_SOURCE _FILE_OFFSET_BITS=64)
 target_compile_options(ext-bitmap-cache-test PRIVATE -Wall -Wextra -Wpedantic -Werror)
 target_link_libraries(ext-bitmap-cache-test PRIVATE ext-test-host InfiltratrCommon::Common OpenSSL::Crypto SQLite::SQLite3 Threads::Threads)
 add_test(NAME ext-bitmap-cache COMMAND ext-bitmap-cache-test)
 # Exercise the exact canonical EXT4 core source compiled into EXT4.so.
 # Its helpers are intentionally private under the production V2-only export
 # map; a test must not demand public symbols that Common V2 forbids.
 add_executable(ext-core-policy-test
   tests/test_canonical_core.c
   native/filesystems/ext4/core/ext4_core.c)
 target_include_directories(ext-core-policy-test PRIVATE
   "${CMAKE_CURRENT_SOURCE_DIR}/native/filesystems/ext4/core")
 target_compile_options(ext-core-policy-test PRIVATE -Wall -Wextra -Wpedantic -Werror)
 add_test(NAME ext-canonical-core-policy COMMAND ext-core-policy-test)
endif()
