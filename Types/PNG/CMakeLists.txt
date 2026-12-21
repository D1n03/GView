include(type)
create_type(PNG)

find_package(ZLIB REQUIRED)
target_link_libraries(PNG PRIVATE ZLIB::ZLIB)

if (NOT EMSCRIPTEN)
    find_package(PNG REQUIRED)
    target_link_libraries(PNG PRIVATE PNG::PNG)
    target_compile_definitions(PNG PRIVATE GVIEW_PNG_WITH_LIBPNG)
endif()
