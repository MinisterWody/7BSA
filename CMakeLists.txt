cmake_minimum_required(VERSION 3.24)
project(SevenBSA VERSION 1.1.0 LANGUAGES C CXX)

# 7BSA: a 7-Zip format plugin (7BSA.dll) for Bethesda BSA/BA2 archives, plus the portable
# archive core it is built on. On Windows (or a MinGW cross build) the plugin DLL is built;
# on Linux the core, developer tools and the test suite are built.

include(CTest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(MINGW)
    # A self-contained DLL: no libstdc++/libgcc/winpthread DLLs next to 7-Zip.
    add_link_options(-static -static-libgcc -static-libstdc++)
endif()
find_package(Threads REQUIRED)

# --- Vendored codecs -------------------------------------------------------------------------
# zlib 1.3.1, unmodified: the version BSArch links (Delphi's System.ZLib), used everywhere.
set(ZLIB_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib-1.3.1)
add_library(sevenbsa_zlib STATIC
    ${ZLIB_DIR}/adler32.c ${ZLIB_DIR}/compress.c ${ZLIB_DIR}/crc32.c ${ZLIB_DIR}/deflate.c
    ${ZLIB_DIR}/infback.c ${ZLIB_DIR}/inffast.c ${ZLIB_DIR}/inflate.c ${ZLIB_DIR}/inftrees.c
    ${ZLIB_DIR}/trees.c ${ZLIB_DIR}/uncompr.c ${ZLIB_DIR}/zutil.c)
target_include_directories(sevenbsa_zlib PUBLIC ${ZLIB_DIR})
if(NOT MSVC)
    target_compile_options(sevenbsa_zlib PRIVATE -w)
endif()

# libdeflate 1.24 and LZ4 1.10.0, unmodified: the versions BSArch links. Only the BSArch-identical
# packer (src/bsarch_pack.cpp) uses them; their symbols get a bsarch_ prefix so they can sit next
# to the tuned copies below.
set(UPSTREAM_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/upstream)
add_library(sevenbsa_upstream_codecs STATIC
    ${UPSTREAM_DIR}/libdeflate-1.24/lib/utils.c
    ${UPSTREAM_DIR}/libdeflate-1.24/lib/arm/cpu_features.c
    ${UPSTREAM_DIR}/libdeflate-1.24/lib/x86/cpu_features.c
    ${UPSTREAM_DIR}/libdeflate-1.24/lib/deflate_compress.c
    ${UPSTREAM_DIR}/libdeflate-1.24/lib/adler32.c
    ${UPSTREAM_DIR}/libdeflate-1.24/lib/zlib_compress.c
    ${UPSTREAM_DIR}/lz4-1.10.0/lib/lz4.c
    ${UPSTREAM_DIR}/lz4-1.10.0/lib/lz4hc.c
    ${UPSTREAM_DIR}/lz4-1.10.0/lib/lz4frame.c
    ${UPSTREAM_DIR}/lz4-1.10.0/lib/xxhash.c)
if(MSVC)
    target_compile_options(sevenbsa_upstream_codecs PRIVATE /FI${UPSTREAM_DIR}/bsarch_prefix.h)
else()
    target_compile_options(sevenbsa_upstream_codecs PRIVATE "SHELL:-include ${UPSTREAM_DIR}/bsarch_prefix.h")
endif()
if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    target_compile_definitions(sevenbsa_upstream_codecs PRIVATE
        LIBDEFLATE_ASSEMBLER_DOES_NOT_SUPPORT_AVX512VNNI LIBDEFLATE_ASSEMBLER_DOES_NOT_SUPPORT_VPCLMULQDQ)
endif()

# Tuned libdeflate 1.23 and LZ4 1.10.0 (patches in third_party/patches) for the other compression
# settings.
set(LIBDEFLATE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/libdeflate-1.23)
add_library(sevenbsa_libdeflate STATIC
    ${LIBDEFLATE_DIR}/lib/utils.c
    ${LIBDEFLATE_DIR}/lib/arm/cpu_features.c
    ${LIBDEFLATE_DIR}/lib/x86/cpu_features.c
    ${LIBDEFLATE_DIR}/lib/deflate_compress.c
    ${LIBDEFLATE_DIR}/lib/deflate_decompress.c
    ${LIBDEFLATE_DIR}/lib/adler32.c
    ${LIBDEFLATE_DIR}/lib/crc32.c
    ${LIBDEFLATE_DIR}/lib/zlib_compress.c
    ${LIBDEFLATE_DIR}/lib/zlib_decompress.c
)
target_include_directories(sevenbsa_libdeflate PUBLIC ${LIBDEFLATE_DIR})
if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    target_compile_definitions(sevenbsa_libdeflate PRIVATE
        LIBDEFLATE_ASSEMBLER_DOES_NOT_SUPPORT_AVX512VNNI LIBDEFLATE_ASSEMBLER_DOES_NOT_SUPPORT_VPCLMULQDQ)
endif()

set(LZ4_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lz4-1.10.0/lib)
add_library(sevenbsa_lz4 STATIC ${LZ4_DIR}/lz4.c ${LZ4_DIR}/lz4hc.c ${LZ4_DIR}/lz4frame.c ${LZ4_DIR}/xxhash.c)
target_include_directories(sevenbsa_lz4 PUBLIC ${LZ4_DIR})

# --- Archive core ----------------------------------------------------------------------------
add_library(sevenbsa_core STATIC src/ba2_core.cpp src/bsa_core.cpp src/bsarch_pack.cpp src/bsarch_stored.cpp)
target_include_directories(sevenbsa_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(sevenbsa_core PUBLIC sevenbsa_libdeflate sevenbsa_lz4 sevenbsa_upstream_codecs sevenbsa_zlib
    Threads::Threads)
target_compile_definitions(sevenbsa_core PUBLIC
    SEVENBSA_HAVE_LIBDEFLATE=1 SEVENBSA_STATIC_LIBDEFLATE=1 SEVENBSA_HAVE_LZ4=1 SEVENBSA_STATIC_LZ4=1)
if(MSVC)
    target_compile_options(sevenbsa_core PRIVATE /W4 /permissive-)
else()
    target_compile_options(sevenbsa_core PRIVATE -Wall -Wextra -Wpedantic)
endif()
if(WIN32)
    target_compile_definitions(sevenbsa_core PUBLIC NOMINMAX)
endif()

# --- 7-Zip plugin: 7BSA.dll + default 7BSA.ini -----------------------------------------------
if(WIN32)
    configure_file(plugin/version.rc.in ${CMAKE_CURRENT_BINARY_DIR}/version.rc @ONLY)
    add_library(sevenbsa_plugin MODULE plugin/plugin.cpp plugin/7BSA.def ${CMAKE_CURRENT_BINARY_DIR}/version.rc)
    set_target_properties(sevenbsa_plugin PROPERTIES PREFIX "" OUTPUT_NAME "7BSA")
    target_include_directories(sevenbsa_plugin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/plugin)
    target_link_libraries(sevenbsa_plugin PRIVATE sevenbsa_core oleaut32 ole32 uuid)
    if(MINGW)
        target_link_options(sevenbsa_plugin PRIVATE -s)
    endif()
    add_custom_command(TARGET sevenbsa_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_CURRENT_SOURCE_DIR}/plugin/7BSA.ini $<TARGET_FILE_DIR:sevenbsa_plugin>/7BSA.ini)
endif()

# --- Developer command-line tools (also drive the test suite) --------------------------------
add_executable(sevenbsa_extract tools/archive_extract.cpp)
add_executable(sevenbsa_pack_backend tools/archive_pack_backend.cpp)
foreach(tool sevenbsa_extract sevenbsa_pack_backend)
    target_link_libraries(${tool} PRIVATE sevenbsa_core)
    if(MINGW)
        target_link_options(${tool} PRIVATE -municode)
    endif()
endforeach()
# BSArch-compatible pack/unpack (folder <-> archive), used by the differential tests against BSArch.
add_executable(sevenbsa_bsarch tools/bsarch_tool.cpp)
target_link_libraries(sevenbsa_bsarch PRIVATE sevenbsa_core)

# --- Tests (Linux) ---------------------------------------------------------------------------
if(BUILD_TESTING AND UNIX)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(T ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    set(PACK $<TARGET_FILE_DIR:sevenbsa_pack_backend>)
    set(EXTRACT $<TARGET_FILE_DIR:sevenbsa_extract>)

    # C++ unit and robustness tests
    function(sevenbsa_cpp_test name source)
        add_executable(${name} ${source})
        target_link_libraries(${name} PRIVATE sevenbsa_core)
        target_compile_definitions(${name} PRIVATE SEVENBSA_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    endfunction()
    sevenbsa_cpp_test(core_tests tests/core_tests.cpp)
    sevenbsa_cpp_test(parallel_writer_tests tests/parallel_writer_tests.cpp)
    sevenbsa_cpp_test(bsa_reader_tests tests/bsa_reader_tests.cpp)
    sevenbsa_cpp_test(bsa_hardening tests/robustness/bsa_hardening.cpp)
    sevenbsa_cpp_test(metadata_fuzz tests/robustness/metadata_fuzz.cpp)
    sevenbsa_cpp_test(parity_native_tool tests/parity_native_tool.cpp)
    sevenbsa_cpp_test(parallel_extract_batches tests/parallel_extract_batches.cpp)
    sevenbsa_cpp_test(libdeflate_decode_tests tests/test_libdeflate_decode.cpp)
    sevenbsa_cpp_test(libdeflate_level_reuse_tests tests/test_libdeflate_level_reuse.cpp)
    sevenbsa_cpp_test(raw_lz4_stream_tests tests/test_raw_lz4_stream.cpp)
    sevenbsa_cpp_test(segmented_encoder_tests tests/test_segmented_encoder.cpp)
    sevenbsa_cpp_test(encoder_trace_tests tests/test_encoder_trace.cpp)
    sevenbsa_cpp_test(linked_codec_tests tests/test_linked_codec.cpp)
    sevenbsa_cpp_test(lz4_codec_tests tests/test_lz4_codec.cpp)
    sevenbsa_cpp_test(lz4_bound_tests tests/test_lz4_bound.cpp)
    sevenbsa_cpp_test(bsarch_copy_tests tests/test_bsarch_copy.cpp)
    sevenbsa_cpp_test(bsarch_names_tests tests/test_bsarch_names.cpp)
    sevenbsa_cpp_test(bsarch_levels_tests tests/test_bsarch_levels.cpp)

    add_test(NAME core COMMAND core_tests)
    add_test(NAME parallel_writer COMMAND parallel_writer_tests)
    add_test(NAME bsa_reader COMMAND bsa_reader_tests)
    add_test(NAME bsa_hardening COMMAND bsa_hardening)
    add_test(NAME bsa_fuzz COMMAND bsa_hardening --fuzz)
    add_test(NAME bsa_stress COMMAND bsa_hardening --stress)
    add_test(NAME metadata_fuzz COMMAND metadata_fuzz ${T}/fixtures/metadata_fuzz)
    add_test(NAME parallel_extract_batches COMMAND parallel_extract_batches)
    add_test(NAME libdeflate_decode COMMAND libdeflate_decode_tests)
    add_test(NAME libdeflate_level_reuse COMMAND libdeflate_level_reuse_tests)
    add_test(NAME raw_lz4_stream COMMAND raw_lz4_stream_tests)
    add_test(NAME segmented_encoder COMMAND segmented_encoder_tests)
    add_test(NAME encoder_trace COMMAND encoder_trace_tests)
    add_test(NAME linked_codec COMMAND linked_codec_tests)
    add_test(NAME lz4_codec COMMAND lz4_codec_tests)
    add_test(NAME lz4_bound COMMAND lz4_bound_tests)
    add_test(NAME bsarch_copy COMMAND bsarch_copy_tests)
    add_test(NAME bsarch_names COMMAND bsarch_names_tests)
    add_test(NAME bsarch_levels COMMAND bsarch_levels_tests)

    # Python tests: independent format readers, BSArch/Archive2 reference parity, workflows
    function(sevenbsa_py_test name script)
        add_test(NAME ${name} COMMAND Python3::Interpreter ${T}/${script} ${ARGN})
    endfunction()
    sevenbsa_py_test(bsa_independent_verify bsa_independent_verify.py)
    sevenbsa_py_test(bsa_writer_verify bsa_writer_verify.py)
    sevenbsa_py_test(parity_all_profiles test_parity_native.py $<TARGET_FILE:parity_native_tool>)
    sevenbsa_py_test(parity_parallel test_parallel_native.py $<TARGET_FILE:parity_native_tool>)
    sevenbsa_py_test(parallel_extract test_parallel_extract.py $<TARGET_FILE:sevenbsa_extract>)
    sevenbsa_py_test(archive_info test_archive_info.py $<TARGET_FILE:sevenbsa_extract>)
    sevenbsa_py_test(bsa_layouts test_bsa_layouts.py ${EXTRACT})
    sevenbsa_py_test(metadata_layouts test_metadata_layouts.py ${EXTRACT})
    sevenbsa_py_test(reader_workflows test_reader_workflows.py ${EXTRACT})
    sevenbsa_py_test(streaming_extract test_streaming_extract.py ${EXTRACT})
    sevenbsa_py_test(archive_management test_archive_manage.py ${PACK})
    sevenbsa_py_test(workflow_options test_workflow_options.py ${PACK})
    sevenbsa_py_test(archive_pair test_archive_pair.py ${PACK})
    sevenbsa_py_test(member_encoding test_member_encoding.py ${PACK})
    sevenbsa_py_test(legacy_file_flags test_legacy_file_flags.py ${PACK})
    sevenbsa_py_test(extended_dds test_extended_dds.py ${PACK})
    sevenbsa_py_test(dds_workflow test_dds_workflow.py ${PACK})
    sevenbsa_py_test(cli test_cli.py ${PACK})
    sevenbsa_py_test(parallel_correctness test_parallel_correctness.py ${PACK})
    sevenbsa_py_test(compression_ratio test_compression_ratio.py ${PACK})
    set(W ${CMAKE_CURRENT_BINARY_DIR}/test-work)
    # Byte identity with BSArch: packs and unpacks every recorded case (tests/fixtures/bsarch_reference.json),
    # writing BA2 data straight into the archive; then repacks each archive with and without -copy
    # (what updates do with 7BSA.ini [Update] CopyUnchanged=0/1), which must give the same archive.
    sevenbsa_py_test(bsarch_identity bsarch_diff.py check --tool $<TARGET_FILE:sevenbsa_bsarch>
        --work ${W}/bsarch-identity --repack)
    # The same through the spool (standard output, BSA data).
    sevenbsa_py_test(bsarch_identity_spool bsarch_diff.py check --tool $<TARGET_FILE:sevenbsa_bsarch>
        --work ${W}/bsarch-identity-spool --extra=-spool)
    sevenbsa_py_test(zlib_store_policy test_zlib_store_policy.py ${PACK} ${W}/zlib-store-policy)
    sevenbsa_py_test(streaming_writer test_streaming_writer.py ${PACK} ${W}/streaming-writer)
    sevenbsa_py_test(codec_cache test_codec_cache.py ${PACK} ${W}/codec-cache)
    sevenbsa_py_test(libdeflate_adaptive test_libdeflate_adaptive.py ${PACK} ${W}/libdeflate-adaptive)
    sevenbsa_py_test(libdeflate_content test_libdeflate_content.py ${PACK} ${W}/libdeflate-content)
    sevenbsa_py_test(libdeflate_best test_libdeflate_best.py ${PACK} ${W}/libdeflate-best)
    sevenbsa_py_test(segmented_archive test_segmented_archive.py ${PACK} ${W}/segmented-archive)
    sevenbsa_py_test(linked_archive test_linked_archive.py ${PACK} ${W}/linked-archive)
    sevenbsa_py_test(auto_codec test_auto_codec.py ${PACK} ${W}/auto-codec)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        sevenbsa_py_test(limits test_limits.py ${PACK} ${W}/limits)
    endif()
endif()
