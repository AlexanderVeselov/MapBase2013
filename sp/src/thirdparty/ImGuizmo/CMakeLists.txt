# ImGuizmo (https://github.com/CedricGuillemet/ImGuizmo, MIT), commit 5b473bc30438dc128520b90b688745bca85c4a91.
# Only the gizmo itself is kept. Built as its own library: the client's compile definitions
# rename CRT functions.
add_library(imguizmo STATIC ImGuizmo.cpp ImGuizmo.h)
target_include_directories(imguizmo PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(imguizmo PUBLIC imgui)
