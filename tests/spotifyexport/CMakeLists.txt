# Spotify's data export as the library (app/SpotifyExport) and the clean-up of the old Spotify sign-ins
# (app/LegacySpotify): standalone, compiled straight into the test with the ZIP reader of app/HistoryImport.
add_executable(spotifyexport_test spotifyexport_test.cpp spotifylogin_test.cpp
                                  ${CMAKE_SOURCE_DIR}/src/app/SpotifyLogin.cpp ${CMAKE_SOURCE_DIR}/src/app/RemoteAuth.cpp
                                  ${CMAKE_SOURCE_DIR}/src/app/RemoteHttp.cpp
                                  ${CMAKE_SOURCE_DIR}/src/app/SpotifyExport.cpp
                                  ${CMAKE_SOURCE_DIR}/src/app/LegacySpotify.cpp ${CMAKE_SOURCE_DIR}/src/app/HistoryImport.cpp
                                  ${CMAKE_SOURCE_DIR}/src/app/ListenStats.cpp ${CMAKE_SOURCE_DIR}/src/app/Updater.cpp)
target_link_libraries(spotifyexport_test PRIVATE st_catalog st_core)
if(WIN32)
    target_link_libraries(spotifyexport_test PRIVATE bcrypt crypt32 ws2_32)
else()
    find_package(OpenSSL 3 REQUIRED COMPONENTS Crypto)
    target_link_libraries(spotifyexport_test PRIVATE OpenSSL::Crypto)
endif()
target_compile_definitions(spotifyexport_test PRIVATE ST_SPOTIFYEXPORT_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
