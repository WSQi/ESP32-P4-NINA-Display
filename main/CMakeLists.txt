set(LV_DEMO_DIR ../managed_components/lvgl__lvgl/demos)
file(GLOB_RECURSE LV_DEMOS_SOURCES ${LV_DEMO_DIR}/*.c)

set(nina_srcs
    main.c tasks.c fork_lean_stubs.c axi_qos.c power_mgmt.c jpeg_utils.c stb_image.c image_red_remap.c perf_monitor.c ota_github.c
         http_fetch.c poll_task.c image_page_poll.c radar_sites.c rainviewer.c time_parse.c wifi_join.c
         board_detect.c board_profile.c screen_geom.c
         nina_connection.c nina_client.c nina_api_fetchers.c nina_sequence.c nina_websocket.c
         net_diag.c net_trace.c allsky_client.c json_client.c ha_client.c ha_dashboard.c brightness_rules.c auto_brightness.c adsb_client.c adsb_basemap.c octoprint_client.c octoprint_appkeys.c goes_client.c weather_client.c telemetry.c moon_ephemeris.c moon_sphere.cpp moon_interaction.c spotify_auth.c spotify_client.c spotify_presence.c spotify_presence_logic.c demo_data.c
         audio_alert.c
         app_config.c settings_table.c control_registry.c web_server.c web_async.c web_route_auth.c web_handlers_config.c web_handlers_display.c web_handlers_system.c web_handlers_allsky.c web_handlers_json.c web_handlers_ha.c web_handlers_brightness.c web_handlers_octoprint.c web_handlers_spotify.c web_handlers_image_display.c web_handlers_pages.c web_handlers_control.c web_handlers_auth.c web_handlers_wifi.c web_handlers_logs.c log_capture.c crash_log.c mqtt_ha.c
         ui/page_registry.c ui/page_order.c ui/nina_dashboard.c ui/nina_dashboard_update.c ui/nina_nav_arbiter.c ui/nina_thumbnail.c ui/nina_graph_overlay.c ui/graph_downsample.c ui/nina_graph_controls.c ui/nina_sysinfo.c ui/nina_summary.c ui/nina_allsky.c ui/nina_tile_grid.c ui/nina_json.c ui/nina_ha.c ui/nina_adsb.c ui/nina_octoprint.c ui/octoprint_layout_bento.c ui/octoprint_layout_glass.c ui/nina_image_page.c ui/nina_sky_scene.c ui/nina_layout_ground.c ui/nina_layout_skywords.c ui/nina_subbar.c ui/nina_layout_image.c ui/nina_layout_rail.c ui/nina_layout_rings.c ui/ui_text_fit.c ui/nina_clock.c ui/nina_spotify.c ui/settings_hub.c ui/settings_wifi.c ui/themes.c ui/ui_styles.c ui/ui_helpers.c
         ui/nina_toast.c ui/nina_event_log.c ui/nina_alerts.c ui/nina_safety.c ui/nina_session_stats.c ui/lv_font_material_safety.c ui/lv_font_material_icons_idle.c ui/lv_font_material_ha_24.c ui/lv_font_warning_128.c ui/lv_font_superscript_24.c ui/lv_font_playfair_228.c ui/lv_font_playfair_90.c ui/lv_font_overpass_27.c ui/lv_font_overpass_16.c ui/lv_font_montserrat_64.c ui/lv_font_montserrat_bold_22.c ui/lv_font_montserrat_bold_28.c ui/lv_font_montserrat_bold_56.c ui/lv_font_cjk_40.c ui/lv_font_cjk_supp_40.c ui/lv_font_cjk_22.c ui/lv_font_cjk_rest_22.c ui/lv_font_saira_black_300.c ui/lv_font_saira_black_230.c ui/lv_font_saira_black_110.c ui/lv_font_saira_black_66.c ui/lv_font_saira_thin_240.c ui/lv_font_saira_thin_84.c ui/lv_font_saira_light_46.c ui/lv_font_bodoni_black_150.c ui/lv_font_bodoni_ital_90.c ui/lv_font_bodoni_ital_44.c ui/lv_font_stencil_190.c ui/lv_font_hanken_black_96.c ui/lv_font_hanken_bold_44.c ui/lv_font_hanken_bold_64.c ui/lv_font_hanken_bold_28.c ui/lv_font_hanken_black_40.c
         ui/nina_setup_screen.c ui/nina_setup_hint.c ui/nina_idle_indicator.c
         ui/nina_info_overlay.c ui/nina_net_debug.c ui/nina_info_camera.c ui/nina_info_mount.c
         ui/nina_info_imagestats.c ui/nina_info_sequence.c ui/nina_info_filter.c ui/nina_info_autofocus.c ui/nina_info_session_stats.c
         ui/nina_ota_prompt.c
         ui/nina_wait_overlay.c
         ui/nina_empty_state.c
         ${LV_DEMOS_SOURCES}
)

# Family source lists. A round-only source (a *_round.c builder, a round-only
# lv_font_*.c) is compiled into the round binary and does not exist in the
# square one; that is what keeps two page sets out of one 8 MB OTA slot.
# CONFIG_* is available here: main/CMakeLists.txt already tests
# CONFIG_NINA_FAMILY_ROUND below, in the family/name guard.
set(nina_round_srcs
    ui/ui_arclabel.c
    ui/nina_adsb_round.c
    ui/nina_layout_dashboard_round.c
    ui/nina_layout_image_round.c
    ui/nina_layout_halo_round.c
    ui/nina_layout_orbit_round.c
    ui/nina_layout_rail_round.c
    ui/nina_layout_rings_round.c
    ui/nina_round_overlay.c
    ui/nina_summary_round.c
    ui/octoprint_layout_bento_round.c
    ui/octoprint_layout_glass_round.c
    ui/nina_clock_round.c
    ui/nina_image_page_round.c
    ui/settings_hub_round.c
    ui/settings_wifi_round.c
    ui/nina_graph_round.c
    ui/lv_font_playfair_200.c
)
set(nina_square_srcs
    ui/octoprint_layout_overlay.c
    ui/octoprint_layout_letterbox.c
    ui/lv_font_overpass_11.c
    ui/lv_font_overpass_13.c
    ui/lv_font_overpass_22.c
    ui/lv_font_playfair_196.c
)
if(CONFIG_NINA_FAMILY_ROUND)
    list(APPEND nina_srcs ${nina_round_srcs})
else()
    list(APPEND nina_srcs ${nina_square_srcs})
endif()

# ── Fork lean build ──────────────────────────────────────────────────────
# This display runs as a Home Assistant / Spotify / Clock panel. The NINA
# instance dashboards and the external image services are not used, so their
# modules are kept out of the build. Upstream rebases only need to re-apply
# these two REMOVE_ITEM lists and the guarded registry/UI block; the C code
# stays untouched behind NINA_LEAN_* so a merge conflicts in one place.
set(NINA_LEAN_EXTERNAL ON)
set(NINA_LEAN_VOICE    ON)
set(NINA_LEAN_PAGES    ON)
if(NINA_LEAN_EXTERNAL)
    list(REMOVE_ITEM nina_srcs
        image_page_poll.c rainviewer.c radar_sites.c goes_client.c
        moon_sphere.cpp moon_interaction.c moon_ephemeris.c
        ui/nina_image_page.c web_handlers_image_display.c
        allsky_client.c web_handlers_allsky.c ui/nina_allsky.c
        adsb_client.c adsb_basemap.c ui/nina_adsb.c
        ui/nina_image_page_round.c ui/nina_adsb_round.c)
endif()
# The NINA instance dashboard stack is still linked: it owns the page
# framework used by Clock/Spotify/HA, and carving it out safely is a separate
# refactor. Flip this when that lands.
set(NINA_LEAN_PAGES    OFF)

idf_component_register(
    SRCS ${nina_srcs}
    INCLUDE_DIRS . ui ${LV_DEMO_DIR}
    # The 21 fragment_*.html tabs are embedded ONLY as their .gz twins (see
    # WEB_GZ_ASSETS below): the plain copies cost ~200 KB of flash and every
    # client that fetches a tab sends Accept-Encoding: gzip. Their
    # _binary_fragment_*_html_start/_end symbols therefore no longer exist --
    # send_embedded_asset() serves the gz copy unconditionally for these.
    # config_ui.html / home_ui.html are gz-only like the fragments (the admin
    # client already needs gzip to load any tab). login.html and setup_ui.html
    # are plain-only: they are served before any UI state exists.
    EMBED_TXTFILES login.html setup_ui.html
    EMBED_FILES favicon.png logo.jpg moon_equirect.jpg
                # Fork: voice-alert PCM clips are not shipped (2.1 MB freed).
                # audio_alert.c keeps its clip ids and call sites but compiles
                # with an empty clip table, so upstream callers still link.
    )

idf_component_get_property(LVGL_LIB lvgl__lvgl COMPONENT_LIB)
target_compile_options(
    ${LVGL_LIB}
    PRIVATE
        -DLV_LVGL_H_INCLUDE_SIMPLE
        -Wno-attributes      # conflicting section attrs in lv_color/lv_math (upstream LVGL issue)
        -Wno-unused-function  # unused atomic.h inlines in lv_freertos.c (upstream ESP-IDF issue)
)

# The root CMakeLists picks the project name from the SDKCONFIG_DEFAULTS string
# before sdkconfig exists, so a menuconfig flip of the family can leave a round
# image named nina-display. That name is esp_app_desc_t.project_name, which the
# OTA family check reads, so a disagreement ships an image that lies about its
# panel. CONFIG_* is available here; fail the build instead. The bare CMake
# PROJECT_NAME is "esp-idf" inside a component, so read the build property that
# actually lands in the image header.
idf_build_get_property(nina_app_name PROJECT_NAME)
if(CONFIG_NINA_FAMILY_ROUND AND NOT "${nina_app_name}" STREQUAL "nina-display-round")
    message(FATAL_ERROR
        "family/name mismatch: CONFIG_NINA_FAMILY_ROUND is set but the project "
        "name is '${nina_app_name}' (expected 'nina-display-round'). Build with "
        "-DSDKCONFIG_DEFAULTS='sdkconfig.defaults;sdkconfig.defaults.round'.")
endif()
if(CONFIG_NINA_FAMILY_SQUARE AND NOT "${nina_app_name}" STREQUAL "nina-display")
    message(FATAL_ERROR
        "family/name mismatch: CONFIG_NINA_FAMILY_SQUARE is set but the project "
        "name is '${nina_app_name}' (expected 'nina-display'). Build with "
        "-DSDKCONFIG_DEFAULTS='sdkconfig.defaults;sdkconfig.defaults.square'.")
endif()

# Custom LVGL malloc backend (routes lv_malloc -> PSRAM). Must be compiled INTO the
# LVGL library, not main: lv_mem.c (inside liblvgl) references lv_*_core, and liblvgl
# is linked after libmain. A single-pass linker would not extract these symbols from
# libmain.a (nothing needs them yet when main is processed), leaving them undefined.
# Building it into liblvgl resolves the reference within the same archive.
target_sources(${LVGL_LIB} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/lv_mem_psram.c)

# Add hardware JPEG decoder for thumbnail feature
idf_component_get_property(JPEG_LIB esp_driver_jpeg COMPONENT_LIB)
target_link_libraries(${COMPONENT_LIB} PRIVATE ${JPEG_LIB})

# Add tgx software 3D renderer (moon sphere). Linked like the JPEG lib above so
# main keeps its implicit dependency on all components (a PRIV_REQUIRES/REQUIRES
# line here would disable that and drop driver/ppa.h, esp_http_server.h, etc.).
idf_component_get_property(TGX_LIB tgx COMPONENT_LIB)
target_link_libraries(${COMPONENT_LIB} PRIVATE ${TGX_LIB})

# NOTE: no -Wl,--wrap=panic_print_char here. Every caller of panic_print_char()
# is inside esp_system/panic.c, the TU that defines it, and --wrap only rewrites
# cross-TU references — the wrapper was linked but never reached. crash_log.c now
# reads the panic detail text back from the core dump instead.

# Build-time generated version header (git tag, sha, branch)
target_include_directories(${COMPONENT_LIB} PRIVATE ${CMAKE_BINARY_DIR}/generated)
add_dependencies(${COMPONENT_LIB} generate_build_version)

# Build-time gzip of the embedded web UI. config_ui.html and home_ui.html are
# embedded twice: the plain copy via EMBED_TXTFILES above (symbols unchanged)
# and a .gz copy generated below; send_embedded_asset() in
# web_handlers_config.c picks between them per request from Accept-Encoding.
# The fragment_*.html tabs are embedded ONLY here, as .gz -- they have no
# plain copy and no _binary_fragment_*_html_start symbol.
# login.html / setup_ui.html are deliberately excluded: both are served on
# paths that must work before any UI state exists, and neither is large enough
# to pay for the extra flash.
set(WEB_GZ_ASSETS
    config_ui.html home_ui.html
    fragment_logs.html fragment_backup.html fragment_api.html fragment_json.html fragment_ha.html
    fragment_clock.html fragment_spotify.html
    fragment_octoprint.html
    fragment_nodes.html fragment_display.html fragment_behavior.html
    fragment_system.html)

if(NINA_LEAN_EXTERNAL)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NINA_LEAN_EXTERNAL=1)
endif()
if(NINA_LEAN_VOICE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE NINA_LEAN_VOICE=1)
endif()

idf_build_get_property(python PYTHON)
idf_build_get_property(project_dir PROJECT_DIR)
set(web_gz_dir ${CMAKE_BINARY_DIR}/generated/gz)
set(web_gz_files "")
foreach(asset IN LISTS WEB_GZ_ASSETS)
    # Plain DEPENDS on the .html, not MAIN_DEPENDENCY: EMBED_TXTFILES already
    # claims each .html as the MAIN_DEPENDENCY of its own embed rule, and a
    # source file may only be the main dependency of one custom command.
    add_custom_command(
        OUTPUT ${web_gz_dir}/${asset}.gz
        COMMAND ${python} ${project_dir}/tools/gzip_asset.py
                ${CMAKE_CURRENT_SOURCE_DIR}/${asset}
                ${web_gz_dir}/${asset}.gz
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${asset}
                ${project_dir}/tools/gzip_asset.py
        COMMENT "Gzipping ${asset}"
        VERBATIM)
    list(APPEND web_gz_files ${web_gz_dir}/${asset}.gz)
endforeach()

add_custom_target(generate_web_gz DEPENDS ${web_gz_files})
add_dependencies(${COMPONENT_LIB} generate_web_gz)

# target_add_binary_data takes each .gz as the MAIN_DEPENDENCY of its .S
# generation, so editing an .html regenerates the .gz and then the .S. It is
# deliberately NOT given DEPENDS generate_web_gz: a target-level dependency
# there would make the (slow) hex conversion of config_ui.html.gz re-run on
# every build, since generate_web_gz is always considered out of date.
foreach(asset IN LISTS WEB_GZ_ASSETS)
    target_add_binary_data(${COMPONENT_LIB} "${web_gz_dir}/${asset}.gz" BINARY)
endforeach()
