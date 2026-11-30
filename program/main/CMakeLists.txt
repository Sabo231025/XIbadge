idf_component_register(
        SRCS 
            "main.c"
            "./gpio/gpio.c"
            "./wifi/wifi.c"
            "./time/time_sync.c"
            "./lcd/lcd.c"
            "./fatfs/fatfs.c"
            "./pages/pages.c"
            "./pages/pages_wifi.c"
            "./pages/pages_settings.c"
            "./pages/pages_gallery.c"
            "./pages/pages_ui.c"
            "./ble/ble.c"
            "./ble/ai_session.c"
            "./audio/audio.c"
            "./audio/audio_diag.c"
            "./voice_capture/voice_capture.c"
            "./voice_capture/voice_loop.c"
            "./nfc/nfc.c"
            "./nfc_action.c"
            "./video_player/video_player.c"
            "./gif_wallpaper/gif_wallpaper.c"
            "./backlight/backlight.c"
            "./power/power.c"
            "./fonts/fonts.c"
            "./fonts/lv_font_cn_16.c"
            # P3-44: generated 资源显式清单(CMake 脚本模式下 GLOB 的 CONFIGURE_DEPENDS 不合法)
            # 新增/删除 generated/*.c 后需同步更新本清单并重新 configure
            # 2026-11-27: 已清理 GuiGuider 示例资源 —— 92 张未被引用的生成图片与
            # 15 个 montserratMedium 字体(全仓无符号引用, 链接期本就不会进固件,
            # 但会拖慢全量编译). 当前仅保留 setup_scr_image 实际用到的 3 个字体.
            "generated/events_init.c"
            "generated/gui_guider.c"
            "generated/guider_fonts/lv_font_aaa_16.c"
            "generated/guider_fonts/lv_font_Acme_Regular_50.c"
            "generated/guider_fonts/lv_font_montserratMedium_16.c"
            "generated/setup_scr_image.c"
            "generated/widgets_init.c"
            "./custom/custom.c"
            # 汐 Live2D 固件资源 + P0 真机自检页（tools/xi_l2d_render/pack.py 生成）
            "./assets/xi_idle.c"
            "./assets/xi_mouth.c"
            "./xi_l2d_test/xi_l2d_test.c"
            "./ai_companion/ai_page.c"
            "./logs/log_sd.c"
            # "./axis/axis.c"
        INCLUDE_DIRS 
            "."
            "./gpio/include/"
            "./wifi/include/"
            "./time/include/"
            "./lcd/include/"
            "./fatfs/include/"
            "./pages/include/"
            "./fonts/"
            "./ble/include/"
            "./audio/include/"
            "./voice_capture/include/"
            "./nfc/include/"
            "./video_player/"
            "./gif_wallpaper/include/"
            "./backlight/"
            "./power/"
            "./custom/"
            "./assets/"
            "./xi_l2d_test/include/"
            "./ai_companion/include/"
            "./logs/"
            ${CMAKE_CURRENT_LIST_DIR}/generated
            ${CMAKE_CURRENT_LIST_DIR}/generated/guider_fonts  # 页面头文件路径
            ${CMAKE_CURRENT_LIST_DIR}/generated/images # 图片头文件路径
            # "./axis/include/"
        PRIV_REQUIRES
            bt
            nvs_flash
            esp_lcd_touch_cst816s
            esp_wifi
            esp_http_client
            spiffs
            sdmmc
            fatfs
            esp_lcd
            esp_driver_gpio
            esp_driver_i2c
            esp_driver_spi
            esp_driver_i2s
            esp_driver_ledc
            spi_flash
            esp_netif
            esp_event
            esp_pm
            esp_adc
            esp_app_format
            espcoredump
            mbedtls
            # OTA 功能已于 2026-11-04 整体下线, 移除 app_update / esp_partition 依赖
)
