// How the control window gets its pixels: Direct3D 11 on Windows, which works
// without a graphics driver too (as in Hyper-V), and OpenGL elsewhere.
#pragma once

struct GLFWwindow;

void render_hints();                    // before the window is created
bool render_start(GLFWwindow* window);  // after ImGui::CreateContext
void render_new_frame();
void render_present(GLFWwindow* window); // draws ImGui's data; waits for the display
void render_stop();
