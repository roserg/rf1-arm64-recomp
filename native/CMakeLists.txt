cmake_minimum_required(VERSION 3.22)
project(rf1_native C CXX ASM)

set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(ANDROID)
    set(RF_PLATFORM_SRCS
        platform/android_rf1.cpp
        shims/audio_android.cpp
    )
    set(RF_PLATFORM_LIBS
        android
        log
        aaudio
        EGL
        GLESv3
        m
        dl
    )
else()
    set(RF_PLATFORM_SRCS
        platform/ohos_rf1.cpp
        shims/audio_ohos.cpp
        shims/gamepad_ohos.cpp
    )
    set(RF_PLATFORM_LIBS
        ace_napi.z
        ace_ndk.z
        hilog_ndk.z
        native_window
        native_display_manager
        ohaudio
        EGL
        GLESv3
        m
        dl
    )
endif()

add_library(rf1 SHARED
    ${RF_PLATFORM_SRCS}
    vm/pe_loader.cpp
    vm/vpp_reader.cpp
    vm/rf_vm.cpp
    shims/win32_shims.cpp
    shims/vpp_assets.cpp
    shims/gr_gles3.cpp
    recomp/rf_recomp_rt.cpp
    recomp/rf_hot_native.cpp
    recomp/rf_recomp_table.cpp
    recomp/rf_recomp_gen_0.cpp
    recomp/rf_recomp_gen_1.cpp
    recomp/rf_recomp_gen_2.cpp
    recomp/rf_recomp_gen_3.cpp
    recomp/rf_recomp_gen_4.cpp
    recomp/rf_recomp_gen_5.cpp
    recomp/rf_recomp_gen_6.cpp
    recomp/rf_recomp_gen_7.cpp
    recomp/rf_recomp_gen_extra.cpp
)

target_include_directories(rf1 PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/platform
    ${CMAKE_CURRENT_SOURCE_DIR}/vm
    ${CMAKE_CURRENT_SOURCE_DIR}/shims
    ${CMAKE_CURRENT_SOURCE_DIR}/recomp
)

target_compile_options(rf1 PRIVATE
    -O2
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-parentheses-equality
    -fno-strict-aliasing
)

target_link_libraries(rf1 PRIVATE
    ${RF_PLATFORM_LIBS}
)
