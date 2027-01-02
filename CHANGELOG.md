# Changelog

## 0.1.0 (unreleased)

- Add engine release versioning and a compiled build information API
- Log the engine version, Git revision, local changes and build mode at startup
- Add an editor About window with build details and clipboard support
- Keep a key, mouse or gamepad press that ends within its own frame
- Keep the release of a key the UI took from reaching the game
- Let a scene's UI leave the keyboard to the game (`Scene::set_rml_accepts_keyboard`, `World.SetUiAcceptsKeyboard`)
- Add fullscreen (`Window::set_fullscreen`, `Window.IsFullscreen` in C#) and `WindowFlag::Hidden`
