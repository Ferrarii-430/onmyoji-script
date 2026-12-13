cmake_minimum_required(VERSION 3.28.1)
project(qtTest LANGUAGES CXX)

# ------------------------------
# 编译设置
# ------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

if(WIN32)
    enable_language(RC)
    string(APPEND CMAKE_RC_FLAGS " -I \"${CMAKE_CURRENT_SOURCE_DIR}/img\"")
endif()

# ------------------------------
# 路径配置
# ------------------------------
# Qt 安装目录（MinGW 版本）
set(CMAKE_PREFIX_PATH
        "D:/QT/6.9.2/mingw_64"
        "D:/vcpkg/installed/x64-mingw-static"
)
#-DCMAKE_TOOLCHAIN_FILE=D:/vcpkg/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x64-mingw-dynamic

# OpenCV
find_package(OpenCV REQUIRED)

# ------------------------------
# Qt 组件
# ------------------------------
find_package(Qt6 REQUIRED COMPONENTS Core Gui Widgets Network)

link_directories(${CMAKE_SOURCE_DIR}/src/lib)

# ------------------------------
# 源码文件
# ------------------------------
add_executable(qtTest WIN32
        # 应用入口
        src/app/main.cpp
        resources.qrc

        # core: 基础设施（日志/配置/路径/事件循环工具/更新检查）
        src/core/AppPaths.h
        src/core/AppVersion.h
        src/core/ConfigTypeEnum.cpp
        src/core/ConfigTypeEnum.h
        src/core/EventLoopUtils.cpp
        src/core/EventLoopUtils.h
        src/core/Logger.cpp
        src/core/Logger.h
        src/core/ProfileStore.cpp
        src/core/ProfileStore.h
        src/core/SettingManager.cpp
        src/core/SettingManager.h
        src/core/UpdateChecker.cpp
        src/core/UpdateChecker.h
        src/core/WindowBindingStore.cpp
        src/core/WindowBindingStore.h

        # platform: Windows 平台能力（进程/DPI/鼠标模拟）
        src/platform/DPIHelper.h
        src/platform/MouseSimulator.cpp
        src/platform/MouseSimulator.h
        src/platform/NtdllMemory.cpp
        src/platform/NtdllMemory.h
        src/platform/ProcessUtils.cpp
        src/platform/ProcessUtils.h
        src/platform/WindowPicker.cpp
        src/platform/WindowPicker.h

        # game: 游戏窗口与截图
        src/game/GameContext.cpp
        src/game/GameContext.h
        src/game/GameWindow.cpp
        src/game/ShishenTable.cpp
        src/game/UiTextReader.cpp
        src/game/GameWindow.h
        src/game/UiTextReader.h
        src/game/capture/CaptureService.cpp
        src/game/capture/CaptureService.h
        src/game/capture/Dx11CaptureShared.h
        src/game/capture/Dx11HookCapture.cpp
        src/game/capture/Dx11HookCapture.h
        src/game/capture/WindowCapture.cpp
        src/game/capture/WindowCapture.h

        # vision: 图像识别（模板匹配/YOLO/OCR/几何工具）
        src/vision/ClassNameCache.cpp
        src/vision/ClassNameCache.h
        src/vision/DetectionCatalog.cpp
        src/vision/DetectionCatalog.h
        src/vision/Geometry.cpp
        src/vision/Geometry.h
        src/vision/ImageIo.h
        src/vision/OcrEngine.cpp
        src/vision/OcrEngine.h
        src/vision/ocr/clipper.cpp
        src/vision/ocr/clipper.hpp
        src/vision/ocr/OcrUtils.cpp
        src/vision/ocr/OcrUtils.h
        src/vision/ocr/OcrStruct.h
        src/vision/ocr/DbNet.cpp
        src/vision/ocr/DbNet.h
        src/vision/ocr/AngleNet.cpp
        src/vision/ocr/AngleNet.h
        src/vision/ocr/CrnnNet.cpp
        src/vision/ocr/CrnnNet.h
        src/vision/ocr/OcrLite.cpp
        src/vision/ocr/OcrLite.h
        src/vision/TemplateMatcher.cpp
        src/vision/TemplateMatcher.h
        src/vision/TemplateRef.cpp
        src/vision/TemplateRef.h
        src/vision/YOLODetector.cpp
        src/vision/YOLODetector.h

        # engine: 脚本动作编排与任务执行
        src/engine/ScriptActions.cpp
        src/engine/ScriptActions.h
        src/engine/TaskRunner.cpp
        src/engine/TaskRunner.h
        src/engine/scenarios/Arena.cpp
        src/engine/scenarios/Arena.h
        src/engine/scenarios/Anniversary999.cpp
        src/engine/scenarios/Anniversary999.h
        src/engine/scenarios/BorderBreakthrough.cpp
        src/engine/scenarios/BorderBreakthrough.h
        src/engine/scenarios/Budokai.cpp
        src/engine/scenarios/Budokai.h
        src/engine/scenarios/NarrowDomain.cpp
        src/engine/scenarios/NarrowDomain.h
        src/engine/scenarios/SixGates.cpp
        src/engine/scenarios/SixGates.h
        src/engine/scenarios/SuperGhostKing.cpp
        src/engine/scenarios/SuperGhostKing.h
        src/engine/scenarios/SuperGhostKingCoop.cpp
        src/engine/scenarios/SuperGhostKingCoop.h
        src/engine/scenarios/GhostWalkScan.cpp
        src/engine/scenarios/GhostWalkScan.h
        src/game/capture/Dx11EntityScanner.cpp
        src/game/capture/Dx11EntityScanner.h
        src/utils/ScenarioHelpers.cpp
        src/utils/ScenarioHelpers.h

        # ui: 界面层
        src/ui/main/mainwindow.cpp
        src/ui/main/mainwindow.h
        src/ui/session/sessionwidget.cpp
        src/ui/session/sessionwidget.h
        src/ui/widgets/ShikigamiPickerDialog.cpp
        src/ui/widgets/ShikigamiPickerDialog.h
        src/ui/session/sessionwidget.ui
        src/ui/editTask/edittaskdialog.cpp
        src/ui/editTask/edittaskdialog.h
        src/ui/editTask/edittaskdialog.ui
        src/ui/bindWindow/BindWindowDialog.cpp
        src/ui/bindWindow/BindWindowDialog.h
        src/ui/bossConfigForm/BossConfigDialog.cpp
        src/ui/bossConfigForm/BossConfigDialog.h
        src/ui/typeOpenCVForm/typeopencvform.cpp
        src/ui/typeOpenCVForm/typeopencvform.h
        src/ui/typeOpenCVForm/typeopencvform.ui
        src/ui/typeOpenCVForm/ScreenCaptureWidget.cpp
        src/ui/typeOpenCVForm/ScreenCaptureWidget.h
        src/ui/waitForm/waitform.cpp
        src/ui/waitForm/waitform.h
        src/ui/waitForm/waitform.ui
        src/ui/ocrForm/OcrForm.cpp
        src/ui/ocrForm/OcrForm.h
        src/ui/ocrForm/RoiPreviewWidget.cpp
        src/ui/ocrForm/RoiPreviewWidget.h
        src/ui/roiClickForm/RoiClickForm.cpp
        src/ui/roiClickForm/RoiClickForm.h
        src/ui/roiClickForm/RoiClickForm.ui
        src/ui/swipeForm/SwipeForm.cpp
        src/ui/swipeForm/SwipeForm.h
        src/ui/swipeForm/SwipeForm.ui
        src/ui/swipeForm/SwipePreviewWidget.cpp
        src/ui/swipeForm/SwipePreviewWidget.h
        src/ui/yoloForm/YoloForm.cpp
        src/ui/yoloForm/YoloForm.h
        src/ui/theme/Theme.cpp
        src/ui/theme/Theme.h
        src/ui/setting/settingdialog.cpp
        src/ui/setting/settingdialog.h
        src/ui/setting/settingdialog.ui
        src/engine/scenarios/Mitama.cpp
        src/engine/scenarios/Mitama.h
        src/engine/scenarios/Awakening.cpp
        src/engine/scenarios/Awakening.h
        src/engine/scenarios/ScenarioRegistry.cpp
        src/engine/scenarios/ScenarioRegistry.h
        src/engine/scenarios/GuessCollect.cpp
        src/engine/scenarios/GuessCollect.h
)

if(WIN32)
    target_sources(qtTest PRIVATE img/logo.rc)
endif()

# 构建产物（exe）名称，与内部 target 名解耦
set_target_properties(qtTest PROPERTIES OUTPUT_NAME "yys-script")

# ------------------------------
# 宏定义 & 包含目录
# ------------------------------
add_definitions(-DPROJECT_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

include_directories(
        ${CMAKE_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/src/include
)

# ------------------------------
# 链接库
# ------------------------------
target_link_libraries(qtTest
        PRIVATE
        Qt6::Core
        Qt6::Gui
        Qt6::Widgets
        Qt6::Network
        ${OpenCV_LIBS}
        onnxruntime
)

# ------------------------------
# 拷贝资源文件
# ------------------------------
file(COPY ${CMAKE_SOURCE_DIR}/src/injection/
        DESTINATION ${CMAKE_BINARY_DIR}/)

# 注意：hook 目录下的 libdx11_hook.dll 运行时会被注入到游戏进程（LoadLibrary），
# 只要游戏/脚本仍持有它，构建目录里的这份就被系统锁定，configure 阶段的 file(COPY)
# 直接覆盖会报 "Permission denied" 而中断配置。这里先在批量拷贝中排除 hook 目录，
# 再在构建阶段用 copy_if_different 单独拷贝——内容未变化时会跳过，避免覆盖被占用的文件。
# config.json 排除在无条件拷贝之外：它是用户在界面里随时会改的运行配置，
# 每次 configure 都拿源码里的模板覆盖，会把刚配好的优先队列冲掉。
# 只在构建目录里还没有时才初始化一份。
file(COPY ${CMAKE_SOURCE_DIR}/src/resource/
        DESTINATION ${CMAKE_BINARY_DIR}/src/resource/
        PATTERN "hook" EXCLUDE
        PATTERN "config.json" EXCLUDE)

if(NOT EXISTS ${CMAKE_BINARY_DIR}/src/resource/config.json)
    file(COPY ${CMAKE_SOURCE_DIR}/src/resource/config.json
            DESTINATION ${CMAKE_BINARY_DIR}/src/resource/)
endif()

# ------------------------------
# Qt 自动复制依赖 (Qt 6.5+)
# ------------------------------
qt_finalize_executable(qtTest)


# ------------------------------
# Qt DLL 拷贝（MinGW 动态库模式）
# ------------------------------
if(WIN32 AND MINGW)
    # Qt 二进制目录
    set(QT_BIN_DIR "D:/QT/6.9.2/mingw_64/bin")
    set(QT_PLUGINS_DIR "D:/QT/6.9.2/mingw_64/plugins")

    # Qt 核心 DLL
    foreach(QT_LIB Core Gui Widgets Network)
        add_custom_command(TARGET qtTest POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${QT_BIN_DIR}/Qt6${QT_LIB}.dll"
                "$<TARGET_FILE_DIR:qtTest>")
    endforeach()

    # 复制 ONNX Runtime DLL
    add_custom_command(TARGET qtTest POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/src/lib/onnxruntime.dll"
            "$<TARGET_FILE_DIR:qtTest>"
    )

    # 平台插件 qwindows.dll
    add_custom_command(TARGET qtTest POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:qtTest>/plugins/platforms")
    add_custom_command(TARGET qtTest POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${QT_PLUGINS_DIR}/platforms/qwindows.dll"
            "$<TARGET_FILE_DIR:qtTest>/plugins/platforms/")

    # TLS 后端插件：Qt6::Network 通过 QSslSocket 访问 https 时必须加载至少一个
    # TLS 后端插件，否则报 "No functional TLS backend was found"。
    # Windows 上使用 Schannel 后端（qschannelbackend.dll），调用系统 SChannel/CAPI，
    # 复用 Windows 系统证书库，无需额外 OpenSSL DLL 依赖。
    # 注意：qopensslbackend.dll 依赖 libssl/libcrypto DLL，未一同部署时无法加载，故不复制。
    add_custom_command(TARGET qtTest POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
            "$<TARGET_FILE_DIR:qtTest>/plugins/tls")
    add_custom_command(TARGET qtTest POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${QT_PLUGINS_DIR}/tls/qschannelbackend.dll"
            "$<TARGET_FILE_DIR:qtTest>/plugins/tls/")
endif()

# ------------------------------
# 单独拷贝注入用的 hook DLL（copy_if_different：内容一致则跳过，避免覆盖被游戏进程锁定的文件）
# ------------------------------
add_custom_command(TARGET qtTest POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
        "${CMAKE_BINARY_DIR}/src/resource/hook")
add_custom_command(TARGET qtTest POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/src/resource/hook/libdx11_hook.dll"
        "${CMAKE_BINARY_DIR}/src/resource/hook/libdx11_hook.dll")

# ------------------------------
# 可选: 打印调试信息
# ------------------------------
message(STATUS "Qt prefix path: ${CMAKE_PREFIX_PATH}")
message(STATUS "OpenCV include dirs: ${OpenCV_INCLUDE_DIRS}")
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")

# ------------------------------
# 开发用命令行工具（不参与打包，不影响客户端运行环境）
# ------------------------------
# yys-memtool：内存查看（list / ratio / watch / scan / dump / strings），
#              替代原先 tools/*.py，全部走 ntdll，无需 Python 环境
add_executable(yys-memtool
        src/tools/UiMemTool.cpp
        src/game/UiTextReader.cpp
        src/game/UiTextReader.h
        src/platform/NtdllMemory.cpp
        src/platform/NtdllMemory.h
)
target_link_libraries(yys-memtool PRIVATE Qt6::Core)
# 静态链接 MinGW 运行时：构建目录里没有 libstdc++-6.dll 等，动态链接会导致工具无法启动
target_link_options(yys-memtool PRIVATE -static-libgcc -static-libstdc++)
# 与主程序同目录输出：直接复用同目录的 Qt6Core.dll / libwinpthread-1.dll
set_target_properties(yys-memtool PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

# merge-config：构建期合并配置模板（源码 src/tools/MergeConfig.cpp，不依赖 Python）
add_executable(merge-config
        src/tools/MergeConfig.cpp
)
target_link_libraries(merge-config PRIVATE Qt6::Core)
target_link_options(merge-config PRIVATE -static-libgcc -static-libstdc++)
set_target_properties(merge-config PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

# ------------------------------
# 资源同步 & config.json 合并（构建阶段，不依赖 Python）
# ------------------------------
# src/resource 下的静态资源在 configure 阶段由 file(COPY) 同步（config.json、hook 除外）。
# 这里让该目录变化自动触发重新 configure，避免改了资源却要手动重跑 cmake。
set_property(DIRECTORY "${CMAKE_SOURCE_DIR}"
        PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/resource")

# config.json 不能直接覆盖（用户在界面里改的值要保留），每次构建改为「模板合并」：
# 新增/删除的配置项同步过来，用户已有的值保留，内容没变化则不写盘。
add_custom_target(sync-config ALL
        COMMAND "${CMAKE_BINARY_DIR}/merge-config.exe"
                "${CMAKE_SOURCE_DIR}/src/resource/config.json"
                "${CMAKE_BINARY_DIR}/src/resource/config.json"
        COMMENT "同步 config.json（模板合并，保留用户配置）"
        VERBATIM)
add_dependencies(sync-config merge-config)

# 构建目录补齐 MinGW 运行时：动态构建的 exe（主程序、merge-config 等）都需要
# libwinpthread-1.dll，缺了会以 0xC0000135/127 直接退出，且没有任何提示。
get_filename_component(MINGW_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
add_custom_target(copy-mingw-runtime ALL
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MINGW_BIN_DIR}/libwinpthread-1.dll" "${CMAKE_BINARY_DIR}/"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MINGW_BIN_DIR}/libstdc++-6.dll" "${CMAKE_BINARY_DIR}/"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MINGW_BIN_DIR}/libgcc_s_seh-1.dll" "${CMAKE_BINARY_DIR}/"
        COMMENT "补齐 MinGW 运行时 DLL"
        VERBATIM)

# 先备好运行时 DLL，sync-config 里跑的 merge-config.exe 才能启动
add_dependencies(sync-config copy-mingw-runtime)
add_dependencies(qtTest sync-config)
