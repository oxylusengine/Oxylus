#include <fmt/format.h>
#include <memory>
#include <string>
#include <tracy/Tracy.hpp>
#include <utility>

#include "Editor.hpp"
#include "Mcp/McpArgs.hpp"
#include "Mcp/McpRefs.hpp"
#include "Mcp/McpTools.hpp"
#include "Panels/MainViewportPanel.hpp"
#include "Panels/ViewportPanel.hpp"
#include "Utils/SceneManager.hpp"

namespace ox {
constexpr static u32 SCREENSHOT_CAMERA_FRAMES = 2;

// a scene that has a viewport, the focused viewport's scene when the argument is left out
struct ViewArg {
  ViewportPanel* viewport = nullptr;
  EditorScene* scene = nullptr;
};

template <>
struct ArgType<ViewArg> {
  static auto schema(JsonWriter& writer) -> void {
    writer.key("type");
    writer.raw(R"(["string","integer"])");
  }

  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, ViewArg& out)
    -> ArgStatus {
    auto scene = SceneArg{};
    if (const auto status = ArgType<SceneArg>::read(context, path, value, scene); !status) {
      return status;
    }

    auto* viewport = context.editor.main_viewport_panel.find_viewport(scene.editor_scene);
    if (viewport == nullptr) {
      return std::unexpected(
        fmt::format(
          "argument '{}': scene {} has no viewport, scene_focus opens it",
          path,
          std::to_underlying(scene.editor_scene->get_id())
        )
      );
    }

    out = {.viewport = viewport, .scene = scene.editor_scene};

    return {};
  }

  static auto read_absent(ArgContext& context, std::string_view, ViewArg& out) -> ArgStatus {
    auto* viewport = context.editor.main_viewport_panel.preferred_viewport();
    if (viewport == nullptr || viewport->get_scene() == nullptr || viewport->get_scene()->get_scene() == nullptr) {
      return std::unexpected("no viewport shows a scene, open one with scene_open or scene_focus");
    }

    out = {.viewport = viewport, .scene = viewport->get_scene()};
    context.scene = out.scene->get_scene().get();

    return {};
  }
};

// what every view tool takes, declared first like `SceneArgs`
struct ViewArgs {
  ViewArg view = {};

  auto declare(this auto& self, auto& args) -> void {
    args.optional("scene", self.view, "scene id from editor_state, default the focused viewport's scene");
  }

  auto aim(this const ViewArgs& self, Editor&) -> AgentAim {
    return {.spot = ViewSpot{.scene = self.view.scene->get_id()}};
  }
};

static auto viewport_of(Editor& editor, const SceneID scene) -> ViewportPanel* {
  return editor.main_viewport_panel.find_viewport(editor.scene_manager.find_scene(scene));
}

static auto camera_text(const ViewArg& view) -> std::string {
  const auto scene_text = fmt::format("scene {}", std::to_underlying(view.scene->get_id()));
  const auto pose = view.viewport->camera_pose();
  if (!pose.has_value()) {
    return fmt::format("{} has no editor camera", scene_text);
  }

  auto text = fmt::format(
    "{} camera position [{:.3f}, {:.3f}, {:.3f}] yaw {:.2f} pitch {:.2f} fov {:.2f} near {} far {} viewport {}x{}",
    scene_text,
    pose->position.x,
    pose->position.y,
    pose->position.z,
    pose->yaw_pitch.x,
    pose->yaw_pitch.y,
    pose->fov,
    pose->near_clip,
    pose->far_clip,
    static_cast<u32>(pose->viewport_size.x),
    static_cast<u32>(pose->viewport_size.y)
  );
  if (view.viewport->piloted_camera.is_alive()) {
    text += fmt::format(" looking through {}", entity_ref_text(view.viewport->piloted_camera));
  }

  return text;
}

struct ScreenshotArgs : ViewArgs {
  option<flecs::entity> camera = nullopt;
  u32 max_size = 1024;

  auto declare(this auto& self, auto& args) -> void {
    self.ViewArgs::declare(args);
    args.optional("camera", self.camera, "camera entity to look through for this shot, default the editor camera");
    args.optional("max_size", self.max_size, "longest side in pixels", {.min = 64, .max = 4096});
  }
};

// puts the viewport back on the camera it had when the screenshot is done
struct ScreenshotState {
  Editor& editor;
  SceneID scene = SceneID::Invalid;
  u32 max_size = 0;
  flecs::entity_t camera_id = 0;
  flecs::entity_t previous_camera_id = 0;
  std::string camera_label = "editor";
  u64 frames_target = 0;
  std::shared_ptr<AsyncResult<ViewCapture>> capture = {};

  explicit ScreenshotState(Editor& owner) : editor(owner) {}

  ScreenshotState(const ScreenshotState&) = delete;
  auto operator=(const ScreenshotState&) -> ScreenshotState& = delete;

  ~ScreenshotState() {
    if (camera_id == 0) {
      return;
    }

    auto* viewport = viewport_of(editor, scene);
    if (viewport == nullptr) {
      return;
    }

    if (previous_camera_id != 0 && viewport->get_scene() != nullptr) {
      const auto previous = flecs::entity(viewport->get_scene()->get_scene()->world, previous_camera_id);
      if (previous.is_alive()) {
        viewport->piloted_camera = previous;
        return;
      }
    }

    std::ignore = viewport->look_through(nullopt);
  }
};

static auto view_screenshot(Editor& editor, const ScreenshotArgs& args) -> ToolResult {
  ZoneScoped;

  auto state = std::make_shared<ScreenshotState>(editor);
  state->scene = args.view.scene->get_id();
  state->max_size = args.max_size;
  state->frames_target = args.view.viewport->rendered_frames;

  if (args.camera.has_value()) {
    const auto previous = args.view.viewport->piloted_camera;
    if (const auto looked = args.view.viewport->look_through(*args.camera); !looked) {
      return std::unexpected(looked.error());
    }

    state->camera_id = args.camera->id();
    state->previous_camera_id = previous.is_alive() ? previous.id() : 0;
    state->camera_label = entity_ref_text(*args.camera);
    state->frames_target += SCREENSHOT_CAMERA_FRAMES;
  }

  return McpResult::pending([state]() -> option<ToolAnswer> {
    auto* viewport = viewport_of(state->editor, state->scene);
    if (viewport == nullptr) {
      return ToolAnswer(std::unexpected("the viewport was closed before the screenshot finished"));
    }

    if (!state->capture) {
      if (state->camera_id != 0 && viewport->piloted_camera.id() != state->camera_id) {
        return ToolAnswer(
          std::unexpected("another panel took over the viewport camera, close the cinematic editor and retry")
        );
      }

      if (viewport->rendered_frames < state->frames_target) {
        return nullopt;
      }

      state->capture = viewport->capture(state->max_size);

      return nullopt;
    }

    if (!state->capture->is_ready()) {
      return nullopt;
    }

    auto& result = state->capture->result;
    if (!result) {
      return ToolAnswer(std::unexpected(result.error()));
    }

    return ToolAnswer(McpContent(
      fmt::format(
        "scene {}, {}x{}, camera {}",
        std::to_underlying(state->scene),
        result->width,
        result->height,
        state->camera_label
      ),
      std::move(result->png)
    ));
  });
}

struct ViewCameraArgs : ViewArgs {
  option<glm::vec3> position = nullopt;
  option<glm::vec2> yaw_pitch = nullopt;
  option<glm::vec3> look_at = nullopt;
  option<f32> fov = nullopt;
  option<flecs::entity> entity = nullopt;

  auto declare(this auto& self, auto& args) -> void {
    self.ViewArgs::declare(args);
    args.optional("position", self.position, "camera position [x, y, z] in world space");
    args.optional("yaw_pitch", self.yaw_pitch, "[yaw, pitch] in degrees, yaw 0 looks down -Z and turns left");
    args.optional("look_at", self.look_at, "world point [x, y, z] to aim at, instead of yaw_pitch");
    args.optional("fov", self.fov, "vertical field of view in degrees", {.min = 1.0, .max = 179.0});
    args.optional("entity", self.entity, "entity to frame, the same as the F shortcut, can't combine with the rest");
  }

  auto aim(this const ViewCameraArgs& self, Editor& editor) -> AgentAim {
    return self.entity.has_value() ? aim_at(*self.view.scene, *self.entity) : self.ViewArgs::aim(editor);
  }
};

static auto view_camera(Editor&, const ViewCameraArgs& args) -> ToolResult {
  ZoneScoped;

  const auto is_posing = args.position.has_value() || args.yaw_pitch.has_value() || args.look_at.has_value() ||
                         args.fov.has_value();
  if (args.entity.has_value() && is_posing) {
    return std::unexpected("give entity alone, or position, yaw_pitch, look_at and fov");
  }

  if (args.yaw_pitch.has_value() && args.look_at.has_value()) {
    return std::unexpected("give either yaw_pitch or look_at, not both");
  }

  auto& viewport = *args.view.viewport;
  if (args.entity.has_value()) {
    if (const auto focused = viewport.focus_camera_on(*args.entity); !focused) {
      return std::unexpected(focused.error());
    }
  } else if (is_posing) {
    if (const auto set = viewport.set_camera_pose(args.position, args.yaw_pitch, args.look_at, args.fov); !set) {
      return std::unexpected(set.error());
    }
  }

  if (!viewport.camera_pose().has_value()) {
    return std::unexpected(camera_text(args.view));
  }

  return camera_text(args.view);
}

struct ViewPickArgs : ViewArgs {
  glm::vec2 uv = {0.5f, 0.5f};
  option<glm::vec2> pixel = nullopt;
  option<glm::vec2> image_size = nullopt;

  auto declare(this auto& self, auto& args) -> void {
    self.ViewArgs::declare(args);
    args.optional("uv", self.uv, "[u, v] in 0 to 1 over the image, (0, 0) is its top left, default the center");
    args.optional("pixel", self.pixel, "[x, y] in pixels of the screenshot, instead of uv and with image_size");
    args.optional("image_size", self.image_size, "[width, height] of that screenshot");
  }

  auto image_uv(this const ViewPickArgs& self) -> glm::vec2 {
    return self.pixel.has_value() && self.image_size.has_value() ? *self.pixel / *self.image_size : self.uv;
  }

  auto aim(this const ViewPickArgs& self, Editor&) -> AgentAim {
    return {.spot = ViewSpot{.scene = self.view.scene->get_id(), .uv = self.image_uv()}};
  }
};

static auto view_pick(Editor& editor, const ViewPickArgs& args) -> ToolResult {
  ZoneScoped;

  if (args.pixel.has_value() != args.image_size.has_value()) {
    return std::unexpected("give pixel together with image_size");
  }

  if (args.image_size.has_value() && (args.image_size->x < 1.0f || args.image_size->y < 1.0f)) {
    return std::unexpected("image_size must be positive");
  }

  const auto uv = args.image_uv();
  if (uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f) {
    return std::unexpected("the point is outside the image");
  }

  const auto scene_id = args.view.scene->get_id();
  const auto pick = args.view.viewport->request_pick(uv);

  return McpResult::pending([&editor, scene_id, uv, pick]() -> option<ToolAnswer> {
    if (!pick->is_ready()) {
      return nullopt;
    }

    if (!pick->result) {
      return ToolAnswer(std::unexpected(pick->result.error()));
    }

    if (!pick->result->has_value()) {
      return ToolAnswer(McpContent(fmt::format("nothing under uv [{:.4f}, {:.4f}]", uv.x, uv.y)));
    }

    const auto* viewport = viewport_of(editor, scene_id);
    if (viewport == nullptr || viewport->get_scene() == nullptr) {
      return ToolAnswer(std::unexpected("the viewport was closed before the pick finished"));
    }

    const auto entity = flecs::entity(viewport->get_scene()->get_scene()->world, pick->result->value());
    if (!entity.is_alive()) {
      return ToolAnswer(McpContent("the picked entity was deleted"));
    }

    return ToolAnswer(McpContent(fmt::format("uv [{:.4f}, {:.4f}] {}", uv.x, uv.y, entity_ref_text(entity))));
  });
}

auto register_view_tools(McpServer& server) -> void {
  ZoneScoped;

  add_tool(
    server,
    {
      .name = "view_screenshot",
      .title = "Screenshot viewport",
      .description = "Returns the viewport image as a PNG, downscaled so its longest side is at most max_size. It "
                     "shows what the scene renders plus the editor grid and the selection highlight, not the "
                     "gizmos or component icons. With camera the viewport looks through it for the shot and goes "
                     "back afterwards. Waits for the viewport to render, so a hidden or minimized viewport times out.",
      .is_read_only = true,
      .timeout_ms = 30000,
    },
    view_screenshot
  );

  add_tool(
    server,
    {
      .name = "view_camera",
      .title = "Viewport camera",
      .description = "Reads, moves or frames the editor camera. Without arguments besides scene it only reads. "
                     "position with look_at or yaw_pitch moves it instantly, parts left out keep their value, and "
                     "entity frames that entity. Returns the camera: position, yaw and pitch in degrees, fov, clip "
                     "planes, viewport size and the camera entity it looks through, if any.",
      .is_idempotent = true,
    },
    view_camera
  );

  add_tool(
    server,
    {
      .name = "view_pick",
      .title = "Pick entity in viewport",
      .description = "Returns the entity under a point of the viewport image, or nothing. Coordinates refer to the "
                     "latest view_screenshot of the same camera, so move the camera only through view_camera in "
                     "between. Does not change the selection.",
      .is_read_only = true,
      .timeout_ms = 10000,
    },
    view_pick
  );
}
} // namespace ox
