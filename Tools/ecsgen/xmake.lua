-- finds OX_COMPONENT structs and writes their flecs registration, see the ox.components rule
target("ecsgen")
  -- targets that run it in before_build need it linked by then
  set_policy("build.fence", true)

  -- it runs during the build, so a cross build still needs one for this machine
  if not is_plat(os.host()) or not is_arch(os.arch()) then
    set_plat(os.host())
    set_arch(os.arch())
  end

  set_kind("binary")
  set_languages("cxx23")
  add_files("./src/*.cpp")
  -- for the header-only Core types, Oxylus depends on ecsgen so it can't link back
  add_includedirs("../../Oxylus/include")

  add_tests("fixture", { runargs = { "Fixture.hpp", "Fixture.expected.inl" } })
  add_tests("errors", { runargs = { "Errors.hpp", "Errors.expected.txt" } })
  on_test(function(target, opt)
    local tests_dir = path.join(target:scriptdir(), "tests")
    local output = os.tmpfile()
    local errors = os.tmpfile()
    -- from the tests dir, so diagnostics name the header without a path
    local status = os.execv(target:targetfile(), { opt.runargs[1], "bind_fixture_components", output },
      { try = true, curdir = tests_dir, stderr = errors })

    local actual = io.readfile(status == 0 and output or errors)
    os.tryrm(output)
    os.tryrm(errors)
    if actual:trim() == io.readfile(path.join(tests_dir, opt.runargs[2])):trim() then
      return true
    end

    print(actual)
    return false, "differs from " .. opt.runargs[2]
  end)
target_end()
