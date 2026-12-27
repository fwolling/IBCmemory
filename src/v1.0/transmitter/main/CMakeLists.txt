# Shared protocol and configuration headers live in ../../common.
idf_component_register(SRCS "main.c" INCLUDE_DIRS "." "../../common"
    REQUIRES esp_driver_gpio esp_driver_rmt esp_hw_support)
# Player colour: idf.py -DIBC_PLAYER_ID=0 build (0 = BLUE, 1 = RED).
if(DEFINED IBC_PLAYER_ID)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PLAYER_ID=${IBC_PLAYER_ID})
endif()
