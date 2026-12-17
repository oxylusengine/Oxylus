target("Oxylus")
    set_kind("static")
    set_languages("cxx23")
    add_rpathdirs("@executable_path")

    add_includedirs("./include", { public = true })
    add_includedirs("./src/UI", { public = false }) -- For ImGuiSPV_VS.hpp and FS.hpp
    add_files("./src/**.cpp")
    add_forceincludes("tracy/Tracy.hpp")

    add_rules("ox.components", { headers = { { "include/Scene/Components.hpp", "bind_core_components" } } })

    add_options("profile")
    add_options("llvmpipe")

    if has_config("profile") then
        add_defines("TRACY_IMPORTS", { public = true })
        -- the profiler starts its threads when its dll loads. Loaded with ResourceCompiler.dll they'd run the exe's
        -- thread-local initializers before the exe's static CRT is up, so it loads on the first profiler call instead
        if is_plat("windows") then
            add_ldflags("/DELAYLOAD:TracyClient.dll", { public = true, force = true })
            add_shflags("/DELAYLOAD:TracyClient.dll", { public = true, force = true })
            add_syslinks("delayimp", { public = true })
        end
    end

    if is_plat("windows") then
        add_defines("_UNICODE", { force = true, public = true  })
        add_defines("UNICODE", { force = true, public = true  })
        add_defines("WIN32_LEAN_AND_MEAN", { force = true, public = true  })
        add_defines("VC_EXTRALEAN", { force = true, public = true  })
        add_defines("NOMINMAX", { force = true, public = true  })
        add_defines("_WIN32", { force = true, public = true  })
        add_defines("_CRT_SECURE_NO_WARNINGS", { force = true, public = true  })

        remove_files("./src/OS/Linux*")
        remove_files("./src/OS/MacOS*")

        add_defines("OX_PLATFORM_WINDOWS", { public = true })
    elseif is_plat("linux") then
        remove_files("./src/OS/Win32*")
        remove_files("./src/OS/MacOS*")

        add_defines("OX_PLATFORM_LINUX", { public = true })
    elseif is_plat("macosx") then
        remove_files("./src/OS/Win32*")
        remove_files("./src/OS/Linux*")

        add_defines("OX_PLATFORM_MACOSX", { public = true })
    end

    if is_mode("debug")  then
        add_defines("OX_DEBUG", { public = true })
        add_defines("_DEBUG", { public = true })
    elseif is_mode("release") or is_mode("releasedbg") then
        add_defines("OX_RELEASE", { public = true })
        add_defines("NDEBUG", { public = true })
    elseif is_mode("dist") then
        add_defines("OX_DISTRIBUTION", { public = true })
        add_defines("NDEBUG", { public = true })
    end

    -- Library defs
    add_defines(
        "GLM_ENABLE_EXPERIMENTAL",
        "GLM_FORCE_DEPTH_ZERO_TO_ONE",
        { public = true })

    on_config(function (target)
        target:add("includedirs", path.join(target:autogendir(), "version"))

        -- the rmlui package lists its libs in whatever order its install dir gives, and GNU ld needs the
        -- debugger ahead of the core
        local rmlui = target:pkg("rmlui")
        if rmlui then
            local bindings = {"rmlui_debugger"}
            local links = table.wrap(rmlui:get("links"))
            local ordered = {}
            for _, link in ipairs(bindings) do
                if table.contains(links, link) then
                    table.insert(ordered, link)
                end
            end

            for _, link in ipairs(links) do
                if not table.contains(bindings, link) then
                    table.insert(ordered, link)
                end
            end

            rmlui:set("links", ordered)
        end

        if (target:has_tool("cxx", "msvc", "cl")) then
            target:add("defines", "OX_COMPILER_MSVC=1", { force = true, public = true })
            target:add("cxflags", "/arch:AVX2 /permissive- /EHsc /bigobj -wd4100 /Zc:preprocessor", { public = true })
        elseif (target:has_tool("cxx", "clang_cl", "clang-cl")) then
            target:add("defines", "OX_COMPILER_CLANGCL=1", { force = true, public = true })
            target:add("cxflags", "/arch:AVX2 /permissive- /EHsc /bigobj -wd4100", { public = true })
        elseif(target:has_tool("cxx", "clang", "clangxx")) then
            target:add("defines", "OX_COMPILER_CLANG=1", { force = true, public = true })
            target:add("cxflags", "-fPIC", { public = false })
            target:add("cxflags", "-march=native", { public = true })
        elseif target:has_tool("cxx", "gcc", "gxx") then
            target:add("defines", "OX_COMPILER_GCC=1", { force = true, public = true })
            target:add("cxflags", "-fPIC", { public = false })
            target:add("cxflags", "-march=native", { public = true })
        end
    end)

    before_build(function (target)
        import("version", { rootdir = path.join(target:scriptdir(), "..", "xmake") })
        version.generate(target)
    end)

    add_packages(
        "basisu-ox",
        "miniaudio",
        "libsdl3",
        "zpp_bits",
        "enet-ox",
        "flecs",
        "imgui",
        "vk-bootstrap",
        "vulkan-headers",
        "unordered_dense",
        "svector",
        "tracy",
        "fmt",
        "plf_colony",
        "simdutf",
        "joltphysics",
        "meshoptimizer",
        "glm",
        "toml++",
        "loguru",
        "simdjson",
        "rmlui",
        "vir",
        "zstd",
        {public = true})

target_end()
