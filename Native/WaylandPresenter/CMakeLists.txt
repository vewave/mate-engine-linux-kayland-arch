cmake_minimum_required(VERSION 3.21)
project(matee-wayland-presenter VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Qt6 REQUIRED COMPONENTS Gui OpenGL)
find_package(LayerShellQt REQUIRED)

# The dma-buf *validator* (DmabufSocketListener) creates its own offscreen EGL
# context pinned to the NVIDIA dGPU, so the presenter links EGL and the GLES
# driver: EGL is required for the egl* entry points, and GLESv2 is linked so the
# EGL driver can realize a current context for eglCreateImageKHR imports. NOTE:
# this pins only the listener's validation context; the on-screen display window
# (PresenterGlWindow) renders through Qt's QOpenGLWindow, whose EGL device is
# chosen by Qt/EGL at runtime and is NOT pinned here (see review issue #3).
find_library(MATEE_EGL_LIBRARY EGL)
find_library(MATEE_GLESV2_LIBRARY GLESv2)
if(NOT MATEE_EGL_LIBRARY)
    message(FATAL_ERROR "libEGL not found; required for dma-buf import")
endif()

# The GL display path renders through QOpenGLWindow, which
# lives in the Qt6 OpenGL module (GLES2/EGL bindings on top of the EGL/GLESv2
# libs linked above for the dma-buf import).
add_executable(matee-wayland-presenter main.cpp DmabufSocketListener.cpp)
target_link_libraries(matee-wayland-presenter PRIVATE
    Qt6::Gui
    Qt6::OpenGL
    LayerShellQt::Interface
    ${MATEE_EGL_LIBRARY}
    ${MATEE_GLESV2_LIBRARY})
target_compile_options(matee-wayland-presenter PRIVATE -Wall -Wextra -Wpedantic)

install(TARGETS matee-wayland-presenter RUNTIME DESTINATION bin)

include(CTest)
if(BUILD_TESTING)
    add_executable(matee-presenter-protocol-test protocol-test.cpp)
    target_link_libraries(matee-presenter-protocol-test PRIVATE Qt6::Gui)
    add_test(NAME presenter-protocol COMMAND matee-presenter-protocol-test)

    # The release ring is header-only and dependency-free (no Qt/EGL), so its
    # unit test links nothing but libc and keeps the same strict warnings.
    add_executable(matee-presenter-ring-test ring-test.cpp)
    target_compile_options(matee-presenter-ring-test PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME presenter-ring COMMAND matee-presenter-ring-test)
endif()
