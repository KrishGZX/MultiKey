add_rules("mode.debug", "mode.release")
set_policy("package.requires_lock", true)

package("preloader")
    set_homepage("https://github.com/LiteLDev/preloader-android")
    set_description("Preloader Android")
    add_urls("https://github.com/LiteLDev/preloader-android.git")
    add_versions("main", "main")
    add_deps("cmake")
    on_install("android", function (package)
        import("package.tools.cmake").install(package)
    end)
package_end()

add_requires("preloader")
add_requires("nlohmann_json v3.11.3")
add_requires("fmt")

target("MultiKey")
    set_kind("shared")
    set_languages("c++20")
    set_strip("all")
    add_files("src/main.cpp")
    add_includedirs("src")
    add_packages("preloader", "nlohmann_json", "fmt")

    if is_plat("android") then
        set_runtimes("c++_shared")
        add_cxflags("-fPIC", "-O2", "-ffunction-sections", "-fdata-sections", "-fexceptions", "-w")
        add_cxxflags("-fno-rtti")
        add_shflags("-Wl,--gc-sections", "-Wl,--hash-style=gnu", "-Wl,-z,max-page-size=16384",
                    "-Wl,-soname,libMultiKey.so")
        add_links("android", "log", "EGL", "GLESv3", "GLESv2")
    end

    after_build(function (target)
        if not target:is_plat("android") then return end
        import("lib.detect.find_tool")
        local python = find_tool("python3") or find_tool("python")
        local args = {}
        if not python then
            python = find_tool("py")
            if python then table.insert(args, "-3") end
        end
        assert(python, "Python 3 is required to package MultiKey.mcmod")
        table.insert(args, path.join(os.projectdir(), "scripts", "package_mcmod.py"))
        table.insert(args, "--library")
        table.insert(args, target:targetfile())
        table.insert(args, "--version-header")
        table.insert(args, path.join(os.projectdir(), "src", "main.cpp"))
        table.insert(args, "--output")
        table.insert(args, path.join(target:targetdir(), "MultiKey.mcmod"))
        os.vrunv(python.program, args)
    end)

