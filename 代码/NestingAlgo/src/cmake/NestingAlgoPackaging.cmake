include(GNUInstallDirs)

set(NESTINGALGO_PACKAGE_VERSION "${PROJECT_VERSION}" CACHE STRING "Installer package version")

set(NESTINGALGO_INSTALL_BIN_DIR "bin")
set(NESTINGALGO_INSTALL_DOC_DIR "doc")
set(NESTINGALGO_INSTALL_SCRIPT_DIR "script")
set(NESTINGALGO_INSTALL_TOOL_DIR "test_tool")

if(EXISTS "${CMAKE_SOURCE_DIR}/config.json")
    install(FILES "${CMAKE_SOURCE_DIR}/config.json"
        DESTINATION "${NESTINGALGO_INSTALL_BIN_DIR}"
    )
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/pack_dir/bin/logs")
    install(DIRECTORY "${CMAKE_SOURCE_DIR}/pack_dir/bin/logs"
        DESTINATION "${NESTINGALGO_INSTALL_BIN_DIR}"
    )
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/doc/spec/api_outside.md")
    install(FILES "${CMAKE_SOURCE_DIR}/doc/spec/api_outside.md"
        DESTINATION "${NESTINGALGO_INSTALL_DOC_DIR}"
    )
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/doc/deploy_linux_guide.md")
    install(FILES "${CMAKE_SOURCE_DIR}/doc/deploy_linux_guide.md"
        DESTINATION "${NESTINGALGO_INSTALL_DOC_DIR}"
    )
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/doc/nest_error_list_lite.md")
    install(FILES "${CMAKE_SOURCE_DIR}/doc/nest_error_list_lite.md"
        DESTINATION "${NESTINGALGO_INSTALL_DOC_DIR}"
    )
endif()

foreach(script_file IN ITEMS
    "install_daemon_service.cmd"
    "install_daemon_service.ps1"
    "nesting-algo-daemon.service"
    "uninstall_daemon_service.cmd"
    "uninstall_daemon_service.ps1"
)
    if(EXISTS "${CMAKE_SOURCE_DIR}/script/${script_file}")
        install(FILES "${CMAKE_SOURCE_DIR}/script/${script_file}"
            DESTINATION "${NESTINGALGO_INSTALL_SCRIPT_DIR}"
        )
    endif()
endforeach()

if(WIN32 AND EXISTS "${CMAKE_SOURCE_DIR}/pack_dir/tool/integrate_test_tool.exe")
    install(PROGRAMS "${CMAKE_SOURCE_DIR}/pack_dir/tool/integrate_test_tool.exe"
        DESTINATION "${NESTINGALGO_INSTALL_TOOL_DIR}"
    )
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/script/integrate_test_tool/integrate_test_tool.html")
    install(FILES "${CMAKE_SOURCE_DIR}/script/integrate_test_tool/integrate_test_tool.html"
        DESTINATION "${NESTINGALGO_INSTALL_TOOL_DIR}/integrate_test_tool"
    )
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/script/integrate_test_tool/serve_integrate_test_tool.py")
    install(PROGRAMS "${CMAKE_SOURCE_DIR}/script/integrate_test_tool/serve_integrate_test_tool.py"
        DESTINATION "${NESTINGALGO_INSTALL_TOOL_DIR}/integrate_test_tool"
    )
endif()

if(NESTINGALGO_PACKAGE_RESULT_EDITOR AND EXISTS "${CMAKE_SOURCE_DIR}/src/result_editor")
    install(DIRECTORY "${CMAKE_SOURCE_DIR}/src/result_editor/"
        DESTINATION "${NESTINGALGO_INSTALL_TOOL_DIR}/integrate_test_tool/result_editor"
    )
endif()

# ============================================================
# Linux 桌面集成：.desktop 文件 + 图标（安装到系统级路径）
# ============================================================
if(UNIX AND NOT APPLE)
    # Desktop entry → /usr/share/applications/
    if(EXISTS "${CMAKE_SOURCE_DIR}/pack_dir/share/applications/nestingalgo.desktop")
        install(FILES "${CMAKE_SOURCE_DIR}/pack_dir/share/applications/nestingalgo.desktop"
            DESTINATION "/usr/share/applications"
        )
    endif()

    # SVG icon (scalable) → /usr/share/icons/hicolor/scalable/apps/
    if(EXISTS "${CMAKE_SOURCE_DIR}/pack_dir/share/icons/hicolor/scalable/apps/nestingalgo.svg")
        install(FILES "${CMAKE_SOURCE_DIR}/pack_dir/share/icons/hicolor/scalable/apps/nestingalgo.svg"
            DESTINATION "/usr/share/icons/hicolor/scalable/apps"
        )
    endif()

    # PNG icon (256x256) → /usr/share/icons/hicolor/256x256/apps/
    if(EXISTS "${CMAKE_SOURCE_DIR}/pack_dir/share/icons/hicolor/256x256/apps/nestingalgo.png")
        install(FILES "${CMAKE_SOURCE_DIR}/pack_dir/share/icons/hicolor/256x256/apps/nestingalgo.png"
            DESTINATION "/usr/share/icons/hicolor/256x256/apps"
        )
    endif()
endif()

# ============================================================
# CPack 通用配置
# ============================================================
set(CPACK_PACKAGE_NAME "NestingAlgo")
set(CPACK_PACKAGE_VENDOR "zicus")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "CNC nesting algorithm service and tools")
set(CPACK_PACKAGE_VERSION "${NESTINGALGO_PACKAGE_VERSION}")
set(CPACK_PACKAGE_INSTALL_DIRECTORY "NestingAlgo")
set(CPACK_MONOLITHIC_INSTALL ON)

if(WIN32)
    file(TO_CMAKE_PATH "$ENV{SystemRoot}/System32/WindowsPowerShell/v1.0/powershell.exe" NESTINGALGO_POWERSHELL_EXE)
endif()

if(EXISTS "${CMAKE_SOURCE_DIR}/README.md")
    set(CPACK_RESOURCE_FILE_README "${CMAKE_SOURCE_DIR}/README.md")
endif()

if(WIN32)
    if(NOT DEFINED CPACK_GENERATOR)
        set(CPACK_GENERATOR "WIX;NSIS" CACHE STRING "CPack generators to invoke")
    endif()
    set(CPACK_PACKAGE_FILE_NAME "NestingAlgo_${CPACK_PACKAGE_VERSION}_win64")
    set(CPACK_NSIS_DISPLAY_NAME "NestingAlgo")
    set(CPACK_NSIS_PACKAGE_NAME "NestingAlgo")
    set(CPACK_NSIS_CONTACT "ops@example.invalid")
    set(CPACK_NSIS_DEFINES "RequestExecutionLevel admin")

    # NSIS: 创建桌面快捷方式 + 开始菜单 + 自动安装服务
    string(CONCAT NESTINGALGO_NSIS_EXTRA_INSTALL_COMMANDS
        "    DetailPrint \\\"Creating desktop shortcut...\\\"\n"
        "    SetShellVarContext current\n"
        "    CreateShortCut \\\"$DESKTOP\\\\NestingAlgo.lnk\\\" \\\"$INSTDIR\\\\bin\\\\nesting_daemon.exe\\\" \\\"\\\" \\\"$INSTDIR\\\\bin\\\\nesting_daemon.exe\\\" 0\n"
        "    DetailPrint \\\"Installing and starting NestingAlgo Windows service...\\\"\n"
        "    ExecWait '\\\"$INSTDIR\\\\script\\\\install_daemon_service.cmd\\\"' $0\n"
        "    StrCmp $0 \\\"0\\\" +3\n"
        "    MessageBox MB_ICONSTOP \\\"Failed to install or start the NestingAlgo service. See the installer log for details.\\\"\n"
        "    Abort\n"
    )
    string(CONCAT NESTINGALGO_NSIS_EXTRA_UNINSTALL_COMMANDS
        "    DetailPrint \\\"Removing desktop shortcut...\\\"\n"
        "    SetShellVarContext current\n"
        "    Delete \\\"$DESKTOP\\\\NestingAlgo.lnk\\\"\n"
        "    DetailPrint \\\"Stopping and removing NestingAlgo Windows service...\\\"\n"
        "    ExecWait '\\\"$INSTDIR\\\\script\\\\uninstall_daemon_service.cmd\\\"' $0\n"
        "    StrCmp $0 \\\"0\\\" +3\n"
        "    MessageBox MB_ICONSTOP \\\"Failed to stop or remove the NestingAlgo service. Uninstall has been cancelled to avoid leaving a broken service behind.\\\"\n"
        "    Abort\n"
    )
    set(CPACK_NSIS_EXTRA_INSTALL_COMMANDS "${NESTINGALGO_NSIS_EXTRA_INSTALL_COMMANDS}")
    set(CPACK_NSIS_EXTRA_UNINSTALL_COMMANDS "${NESTINGALGO_NSIS_EXTRA_UNINSTALL_COMMANDS}")

    # WIX: 桌面快捷方式
    set(CPACK_WIX_UPGRADE_GUID "B2FD0C44-B7E0-4B3E-8CA8-2C914D41E001")
    set(CPACK_WIX_PRODUCT_GUID "5E9E6518-D83A-4A98-B1B4-8080CF677A01")
    set(CPACK_WIX_PROPERTY_ARPCOMMENTS "NestingAlgo CNC Nesting Algorithm Service")
    set(CPACK_WIX_CMAKE_PACKAGE_INSTALL ON)
    # WiX 桌面快捷方式: 通过 ARP 和广告图标提供基本桌面集成
    # 如需自定义快捷方式可添加 CPACK_WIX_EXTRA_SOURCES
elseif(UNIX AND NOT APPLE)
    if(NOT DEFINED CPACK_GENERATOR)
        set(CPACK_GENERATOR "DEB" CACHE STRING "CPack generators to invoke")
    endif()
    set(CPACK_PACKAGE_FILE_NAME "nestingalgo_${CPACK_PACKAGE_VERSION}_amd64")
    set(CPACK_PACKAGING_INSTALL_PREFIX "/opt/nestingalgo")
    set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
    set(CPACK_DEBIAN_PACKAGE_NAME "nestingalgo")
    set(CPACK_DEBIAN_PACKAGE_MAINTAINER "zicus")
    set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
    set(CPACK_DEBIAN_PACKAGE_PRIORITY "optional")
    set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "amd64")
    set(CPACK_DEBIAN_PACKAGE_DEPENDS "curl, libstdc++6, zlib1g")

    # Debian 维护者脚本 (postinst/prerm) — 自动安装 systemd 服务、开机自启
    if(EXISTS "${CMAKE_SOURCE_DIR}/script/postinst" AND EXISTS "${CMAKE_SOURCE_DIR}/script/prerm")
        set(CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA
            "${CMAKE_SOURCE_DIR}/script/postinst"
            "${CMAKE_SOURCE_DIR}/script/prerm"
        )
    endif()

    # 建议依赖：用于桌面集成的可选包
    set(CPACK_DEBIAN_PACKAGE_SUGGESTS "desktop-file-utils, systemd")
endif()

include(CPack)