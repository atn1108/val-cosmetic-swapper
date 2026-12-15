cmake_minimum_required(VERSION 3.20)
project(win32_mem_overlay LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_executable(mem_overlay WIN32 mem_overlay.cpp)
target_link_libraries(mem_overlay PRIVATE user32 gdi32 shell32)

add_executable(target_demo target_demo.cpp)

add_library(shadow_utoc_hook SHARED shadow_utoc_hook.cpp)
target_link_libraries(shadow_utoc_hook PRIVATE ntdll)

add_executable(val_swapper_gui WIN32 val_swapper_gui.cpp)
target_link_libraries(val_swapper_gui PRIVATE user32 gdi32 shell32 comctl32 ole32 advapi32 bcrypt)

if (MSVC)
    target_compile_options(mem_overlay PRIVATE /W4 /permissive-)
    target_compile_options(target_demo PRIVATE /W4 /permissive-)
    target_compile_options(shadow_utoc_hook PRIVATE /W4 /permissive-)
    target_compile_options(val_swapper_gui PRIVATE /W4 /permissive-)
else()
    target_compile_options(mem_overlay PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(target_demo PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(shadow_utoc_hook PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(val_swapper_gui PRIVATE -Wall -Wextra -Wpedantic)
    if (MINGW)
        target_link_options(mem_overlay PRIVATE -municode -static)
        target_link_options(val_swapper_gui PRIVATE -municode -static)
        target_link_options(shadow_utoc_hook PRIVATE -static-libgcc -static-libstdc++)
    endif()
endif()
