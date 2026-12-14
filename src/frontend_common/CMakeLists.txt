# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later

# SPDX-License-Identifier: GPL-2.0-or-later

add_library(frontend_common STATIC
    config.cpp
    config.h
    profile_import.cpp
    profile_import.h
    recommended_settings.cpp
    recommended_settings.h
    settings_transfer.cpp
    settings_transfer.h
    content_manager.h
    firmware_manager.h
    firmware_manager.cpp
    data_manager.h data_manager.cpp
    play_time_manager.cpp
    play_time_manager.h
    settings_generator.h settings_generator.cpp
    update_installer.h update_installer.cpp
    mod_manager.h mod_manager.cpp
    nx_archive.h nx_archive.cpp
    save_sync.h save_sync.cpp
    save_sync_store.h save_sync_store.cpp)

if (ENABLE_UPDATE_CHECKER)
    target_link_libraries(frontend_common PRIVATE httplib::httplib)
    target_link_libraries(frontend_common PRIVATE nlohmann_json::nlohmann_json)
    target_sources(frontend_common PRIVATE
        update_checker.cpp
        update_checker.h)
    target_link_libraries(frontend_common PRIVATE OpenSSL::SSL OpenSSL::Crypto)
endif()

create_target_directory_groups(frontend_common)
target_link_libraries(frontend_common
    PUBLIC core SimpleIni::SimpleIni frozen::frozen-headers
    PRIVATE common Boost::headers)
if (WIN32)
    # Save sync keeps the Google sign-in encrypted with DPAPI.
    target_link_libraries(frontend_common PRIVATE crypt32)
endif()

# Save sync's built-in Google OAuth client ("Desktop app" type), so players only click Sign in.
# Never commit it: pass it at configure time, from the client JSON the Google Cloud console
# downloads (LICHII_GOOGLE_CLIENT_FILE) or from the LICHII_GOOGLE_CLIENT_ID/_SECRET environment
# variables (CI secrets). Without one, players enter their own client in Settings.
set(LICHII_GOOGLE_CLIENT_FILE "" CACHE FILEPATH "Google OAuth client JSON for save sync")
set(LICHII_GOOGLE_CLIENT_ID "$ENV{LICHII_GOOGLE_CLIENT_ID}")
set(LICHII_GOOGLE_CLIENT_SECRET "$ENV{LICHII_GOOGLE_CLIENT_SECRET}")
if (LICHII_GOOGLE_CLIENT_FILE)
    file(READ "${LICHII_GOOGLE_CLIENT_FILE}" google_client_json)
    string(JSON LICHII_GOOGLE_CLIENT_ID GET "${google_client_json}" installed client_id)
    string(JSON LICHII_GOOGLE_CLIENT_SECRET GET "${google_client_json}" installed client_secret)
endif()
if (LICHII_GOOGLE_CLIENT_ID AND LICHII_GOOGLE_CLIENT_SECRET)
    message(STATUS "Save sync: built-in Google client set")
else()
    message(STATUS "Save sync: no built-in Google client; players enter their own")
endif()
configure_file(save_sync_client.h.in "${CMAKE_CURRENT_BINARY_DIR}/save_sync_client.h" @ONLY)
target_include_directories(frontend_common PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
