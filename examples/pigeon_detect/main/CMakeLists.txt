set(src_dirs        ./ ./gateway ./turret)
set(include_dirs    ./ ./gateway ./turret)
set(requires        pigeon_detect driver esp_timer esp_wifi esp_netif esp_event nvs_flash esp_http_client mbedtls)

idf_component_register(SRC_DIRS ${src_dirs} INCLUDE_DIRS ${include_dirs} REQUIRES ${requires})
