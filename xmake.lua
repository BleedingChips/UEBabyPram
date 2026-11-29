
if os.scriptdir() == os.projectdir() then
    add_rules("mode.debug", "mode.release", "mode.releasedbg", "mode.profile")
    set_languages("cxxlatest")
end

add_requires("ctre")

if os.scriptdir() == os.projectdir() then
    includes("../Potato/")
end

includes("./UEBabyPram/MiniUESource/")

target("UEBabyPram")
    set_kind("static")
    set_languages("cxxlatest")
    add_files("UEBabyPram/*.cpp")
    add_files("UEBabyPram/*.ixx", {public=true})
    add_deps("Potato")
    add_packages("ctre")
target_end()

if true then

    target("UEBabyPramInsightParser")
        set_kind("static")
        set_languages("cxxlatest")
        add_files("UEBabyPram/UEBabyPramInsightParser/**.cpp")
        add_files("UEBabyPram/UEBabyPramInsightParser/**.ixx", {public=true})
        add_includedirs("UEBabyPram/UEBabyPramInsightParser/")
        add_headerfiles("UEBabyPram/UEBabyPramInsightParser/**.h")
        add_deps("Potato")
        add_deps("UEBabyPramMiniUESource", {public = true})
    target_end()

end

if os.scriptdir() == os.projectdir() then
    set_project("UEBabyPram")

    for _, file in ipairs(os.files("Test/*.cpp")) do

        local name = path.basename(file)

        target(name)
            set_kind("binary")
            add_files(file)
            add_deps("UEBabyPram") 
        target_end()

    end

    -- The tests of the insight parser library need the library itself, and the dependencies of the tool which links it,
    -- so they are defined apart from the tests which only need UEBabyPram: Test/InsightParser/*.cpp.
    for _, file in ipairs(os.files("Test/InsightParser/*.cpp")) do

        local name = path.basename(file)

        target(name)
            set_kind("binary")
            add_files(file)
            add_deps("Potato")
            add_deps("UEBabyPramInsightParser")
            add_packages("re2")
            add_syslinks("advapi32", "dbghelp", "ole32", "oleaut32", "version", "crypt32", "wbemuuid", "shlwapi", "userenv")
        target_end()

    end
end

if os.scriptdir() == os.projectdir() then
    
    add_requires("re2")

    -- The tests of the insight filter need the filter modules themselves, so the target carries the modules
    -- which the query system is built from and only the sources which those modules need.
    for _, file in ipairs(os.files("Test/InsightFilter/*.cpp")) do

        local name = path.basename(file)

        target(name)
            set_kind("binary")
            add_files(file)
            add_files("UEBabyPramInsightFilter/*.ixx")
            add_files("UEBabyPramInsightFilter/UEBabyPramInsightFilterEventFilter.cpp")
            add_files("UEBabyPramInsightFilter/UEBabyPramInsightFilterEventQuery.cpp")
            add_files("UEBabyPramInsightFilter/UEBabyPramInsightFilterMemoryQuery.cpp")
            add_deps("Potato")
            add_deps("UEBabyPramInsightParser")
            add_packages("re2")
            add_syslinks("advapi32", "dbghelp", "ole32", "oleaut32", "version", "crypt32", "wbemuuid", "shlwapi", "userenv")
        target_end()

    end
    
    target("UEBabyPramLogFilter")
        set_kind("binary")
        add_files("UEBabyPramLogFilter/*.cpp")
        add_files("UEBabyPramLogFilter/*.ixx")
        add_deps("Potato")
        add_deps("UEBabyPram")
        add_packages("re2")
    target_end()

    task("build-logfilter-skill")
        set_menu {
            usage       = "xmake build-logfilter-skill [options]",
            description = "Build UEBabyPramLogFilter in release mode and package as a skill directory.",
            options     = {
                {nil, "output", "kv", nil, "Output directory for the skill (default: projectdir/Skills)"}
            }
        }
        on_run(function ()
            import("core.base.option")

            local outdir   = option.get("output") or path.join(os.projectdir(), "Skills")
            local skilldir = path.join(outdir, "uebabypram-log-filter")
            local scriptsdir = path.join(skilldir, "scripts")
            local template = path.join(os.projectdir(), "UEBabyPramLogFilter", "skill-template")

            print("[1/3] Copying skill-template to %s", skilldir)
            os.tryrm(skilldir)
            os.cp(path.join(template, "*"), skilldir)

            -- The target is installed instead of copying the executable by hand, so the runtime
            -- libraries which the executable depends on (ex: the package DLLs) are deployed as well.
            local installdir = path.join(skilldir, ".install")

            print("[2/3] Configuring and building UEBabyPramLogFilter (release)...")
            os.exec("xmake f -m release -c")
            os.exec("xmake build UEBabyPramLogFilter")
            os.tryrm(installdir)
            os.exec("xmake install -o \"%s\" UEBabyPramLogFilter", installdir)

            print("[3/3] Copying the installed files to %s", scriptsdir)
            os.mkdir(scriptsdir)
            os.cp(path.join(installdir, "bin", "*"), scriptsdir)
            os.tryrm(installdir)

            cprint("${bright green}Skill built successfully at %s", skilldir)
        end)

    target("UEBabyPramInsightFilter")
        set_kind("binary")
        add_files("UEBabyPramInsightFilter/*.cpp")
        add_files("UEBabyPramInsightFilter/*.ixx")
        add_deps("Potato")
        add_deps("UEBabyPramInsightParser")
        add_packages("re2")
    target_end()

    task("build-insight-filter-skill")
        set_menu {
            usage       = "xmake build-insight-filter-skill [options]",
            description = "Build UEBabyPramInsightFilter in release mode and package as a skill directory.",
            options     = {
                {nil, "output", "kv", nil, "Output directory for the skill (default: projectdir/Skills)"}
            }
        }
        on_run(function ()
            import("core.base.option")

            local outdir   = option.get("output") or path.join(os.projectdir(), "Skills")
            local skilldir = path.join(outdir, "uebabypram-insight-filter")
            local scriptsdir = path.join(skilldir, "scripts")
            local template = path.join(os.projectdir(), "UEBabyPramInsightFilter", "skill-template", "uebabypram-insight-filter")

            print("[1/3] Copying skill-template to %s", skilldir)
            os.tryrm(skilldir)
            os.mkdir(skilldir)
            os.cp(path.join(template, "*"), skilldir)

            -- The target is installed instead of copying the executable by hand, so the runtime
            -- libraries which the executable depends on (ex: the package DLLs) are deployed as well.
            local installdir = path.join(skilldir, ".install")

            print("[2/3] Configuring and building UEBabyPramInsightFilter (release)...")
            os.exec("xmake f -m release -c")
            os.exec("xmake build UEBabyPramInsightFilter")
            os.tryrm(installdir)
            os.exec("xmake install -o \"%s\" UEBabyPramInsightFilter", installdir)

            print("[3/3] Copying the installed files to %s", scriptsdir)
            os.mkdir(scriptsdir)
            os.cp(path.join(installdir, "bin", "*"), scriptsdir)
            os.tryrm(installdir)

            cprint("${bright green}Skill built successfully at %s", skilldir)
        end)
end






