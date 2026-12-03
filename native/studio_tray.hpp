#pragma once

struct GLFWwindow;

namespace studio { namespace tray {

// These operations run on the GLFW thread. Apply visibility changes at the next
// frame boundary, outside the ImGui and swapchain passes.
void request_hide();
bool hide_failed();
bool update(GLFWwindow* window); // true when the window has just been shown
void shutdown();

}}
