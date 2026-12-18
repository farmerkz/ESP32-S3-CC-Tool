idf_build_get_property(project_dir PROJECT_DIR)
set(ENV_CONFIG_FILE "${project_dir}/.env")
set(ENV_CONFIG_HEADER "${CMAKE_CURRENT_BINARY_DIR}/default_env_config.h")

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    if(EXISTS "${ENV_CONFIG_FILE}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ENV_CONFIG_FILE}")
    endif()

    execute_process(
        COMMAND "${PYTHON}" "${project_dir}/tools/gen_env_config.py" "${ENV_CONFIG_FILE}" "${ENV_CONFIG_HEADER}"
        RESULT_VARIABLE env_cfg_res
        OUTPUT_VARIABLE env_cfg_out
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT env_cfg_res EQUAL 0)
        message(FATAL_ERROR "Не удалось сгенерировать default_env_config.h из .env (код: ${env_cfg_res})")
    endif()
    if(env_cfg_out)
        message(STATUS "${env_cfg_out}")
    endif()
endif()

idf_component_register(
    SRCS
        "main.cpp"
        "cc_lowlevel.cpp"
        "chip_ops.cpp"
        "ihex_decoder.cpp"
        "image_store.cpp"
        "wifi_manager.cpp"
        "web_server.cpp"
        "mcp_server.cpp"
        "status_led.cpp"
    INCLUDE_DIRS
        "."
    PRIV_INCLUDE_DIRS
        "${CMAKE_CURRENT_BINARY_DIR}"
    EMBED_TXTFILES
        "${CMAKE_CURRENT_LIST_DIR}/web/index.html"
        "${CMAKE_CURRENT_LIST_DIR}/web/script.js"
        "${CMAKE_CURRENT_LIST_DIR}/web/lang.json"
        "${CMAKE_CURRENT_LIST_DIR}/web/ihex_parser.js"
)
