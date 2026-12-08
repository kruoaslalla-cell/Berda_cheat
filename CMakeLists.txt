cmake_minimum_required(VERSION 3.18)
project(berda_esp CXX C)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(TP          ${CMAKE_SOURCE_DIR}/third_party)
set(IMGUI_DIR   ${TP}/imgui)
set(DOBBY_LIB   ${TP}/Dobby/libdobby.a)
set(DOBBY_INC   ${TP}/Dobby/include)
if(NOT EXISTS ${DOBBY_LIB})
message(FATAL_ERROR "Dobby static lib not found: ${DOBBY_LIB}")
endif()
set(IMGUI_SRC
${IMGUI_DIR}/imgui.cpp
${IMGUI_DIR}/imgui_draw.cpp
${IMGUI_DIR}/imgui_tables.cpp
${IMGUI_DIR}/imgui_widgets.cpp
${IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
set(ESP_SRC
${CMAKE_SOURCE_DIR}/esp.cpp
${CMAKE_SOURCE_DIR}/bypass_berda.cpp)
add_library(esp SHARED ${ESP_SRC} ${IMGUI_SRC})
target_link_libraries(esp ${DOBBY_LIB})
target_include_directories(esp PRIVATE
${IMGUI_DIR}
${IMGUI_DIR}/backends
${DOBBY_INC})
target_compile_definitions(esp PRIVATE
IMGUI_IMPL_OPENGL_ES3=1
GL_GLEXT_PROTOTYPES=1)

# УБРАНО: -mbranch-protection=bti (крашит MediaTek/старые Snapdragon)
# УБРАНО: 16-KB page-size (крашит dlopen на Android < 15, включая Redmi Note 8 Pro/13C)
target_compile_options(esp PRIVATE
-O2 -fvisibility=hidden -fvisibility-inlines-hidden
-fno-strict-aliasing -Wall -Wno-unused-function -Wno-macro-redefined)

target_link_libraries(esp ${DOBBY_LIB} GLESv3 EGL android log dl)
set_target_properties(esp PROPERTIES OUTPUT_NAME "esp" PREFIX "lib")
