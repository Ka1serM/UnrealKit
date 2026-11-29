find_program(UNREALKIT_TEST_BLENDER blender DOC "The Blender of the map export tests")
set(cooks "${PROJECT_SOURCE_DIR}/external/CppUE5Parse/tests/Paks/Windows")

include("${PROJECT_SOURCE_DIR}/cmake/Importers.cmake")
unrealkit_add_blender_extension(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/blender_extension")

add_subdirectory("${PROJECT_SOURCE_DIR}/external/CppUE5Parse/tests/RefGen" refgen)

add_executable(unrealkit_map_e2e e2e/MapDriver.cpp)
target_link_libraries(unrealkit_map_e2e PRIVATE UnrealKit::UnrealKit ue5parse_refgen_natives)
target_compile_options(unrealkit_map_e2e PRIVATE -fno-exceptions)

set(maps /Game/Maps/L_Ref.L_Ref /Game/Maps/L_Ref_Sub.L_Ref_Sub /Game/Maps/L_RefLit.L_RefLit /Game/Maps/L_RefWP.L_RefWP /Game/Maps/L_RefLitWP.L_RefLitWP
    /Game/Catalog/Maps/L_LevelInstanceSource.L_LevelInstanceSource)
file(GLOB references CONFIGURE_DEPENDS "${cooks}/*.json")
foreach(reference IN LISTS references)
    get_filename_component(version "${reference}" NAME_WLE)
    foreach(map IN LISTS maps)
        string(REGEX REPLACE ".*\\." "" name "${map}")
        set(test map_${version}_${name})
        add_test(NAME ${test}
            COMMAND ${BLENDER_TEST_COMMAND} --blender "${UNREALKIT_TEST_BLENDER}" --work "${CMAKE_CURRENT_BINARY_DIR}/${test}"
                    -- $<TARGET_FILE:unrealkit_map_e2e> "${cooks}" ${version} "${map}")
        set_tests_properties(${test} PROPERTIES SKIP_RETURN_CODE 77 LABELS e2e RESOURCE_LOCK blender_port)
    endforeach()
endforeach()
