# The encrypted password vault. All cryptography is OpenSSL's; the Linux key
# store (Secret Service) is loaded at run time, so nothing else is needed to build.
add_library(zepra_vault STATIC vault.cpp device_key_store.cpp)
target_compile_features(zepra_vault PUBLIC cxx_std_20)
target_include_directories(zepra_vault PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
if(OPENSSL_LIBRARIES)
    target_include_directories(zepra_vault PRIVATE ${OPENSSL_INCLUDE_DIRS} ${OPENSSL_INCLUDE_DIR})
    # FindOpenSSL and pkg-config name the libraries differently; both work here
    if(TARGET OpenSSL::Crypto)
        target_link_libraries(zepra_vault PUBLIC OpenSSL::Crypto)
    else()
        target_link_libraries(zepra_vault PUBLIC ${OPENSSL_LIBRARIES})
    endif()
endif()
target_link_libraries(zepra_vault PUBLIC ${CMAKE_DL_LIBS})
