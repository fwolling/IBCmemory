# Shared protocol and configuration headers live in ../../common.
idf_component_register(SRCS "main.c" "detector.c" "game.c" INCLUDE_DIRS "." "../../common"
    REQUIRES esp_driver_gpio esp_driver_gptimer esp_driver_rmt esp_driver_uart
             esp_driver_usb_serial_jtag esp_timer esp_hw_support led_strip)
