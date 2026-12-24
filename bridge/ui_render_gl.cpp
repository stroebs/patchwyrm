#include <GLFW/glfw3.h>
#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl2.h>

#include "ui_render.hpp"

void render_hints()
{
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 1); // the plainest OpenGL is enough
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 1);
}

bool render_start(GLFWwindow* window)
{
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);
    return ImGui_ImplGlfw_InitForOpenGL(window, true) && ImGui_ImplOpenGL2_Init();
}

void render_new_frame() { ImGui_ImplOpenGL2_NewFrame(); }

void render_present(GLFWwindow* window)
{
    int w = 0, h = 0;
    glfwGetFramebufferSize(window, &w, &h);
    glViewport(0, 0, w, h);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    ImGui_ImplOpenGL2_RenderDrawData(ImGui::GetDrawData());
    glfwSwapBuffers(window);
}

void render_stop() { ImGui_ImplOpenGL2_Shutdown(); }
