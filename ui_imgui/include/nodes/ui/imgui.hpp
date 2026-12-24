#pragma once
#include <filesystem>
#include <memory>

#include "GUI/widget.h"
#include "nodes/ui/api.h"
RUZINO_NAMESPACE_OPEN_SCOPE
class Stage;

class NodeSystem;
class NodeTree;
struct Node;

// Optional owner for graphs evaluated together outside this widget.
// The host draws its controls above the canvas, then syncs the restored
// tree inside the editor context. Ordinary editors use the local executor.
struct NodeGraphExecution {
    virtual ~NodeGraphExecution() = default;
    virtual bool draw_header() = 0;  // true when the host owns this frame
    virtual void sync_nodes(NodeTree& tree) = 0;
    virtual void request_run() = 0;
    // Return true when the host has edited serialized node settings.
    virtual bool draw_node_menu(NodeTree&, Node&) { return false; }
};

struct NODES_UI_IMGUI_API NodeSystemStorage {
    virtual ~NodeSystemStorage() = default;
    virtual void save(const std::string& data) = 0;
    virtual std::string load() = 0;
};

struct NODES_UI_IMGUI_API NodeWidgetSettings {
    virtual ~NodeWidgetSettings() = default;
    NodeWidgetSettings();

    virtual std::string WidgetName() const
    {
        return {};
    }

    std::shared_ptr<NodeSystem> system;
    std::shared_ptr<NodeGraphExecution> execution;
    virtual std::unique_ptr<NodeSystemStorage> create_storage() const = 0;

    friend class NodeWidget;
};

struct NODES_UI_IMGUI_API FileBasedNodeWidgetSettings
    : public NodeWidgetSettings {
    std::filesystem::path json_path;
    std::unique_ptr<NodeSystemStorage> create_storage() const override;

    std::string WidgetName() const override;
};

struct NullStorage : public NodeSystemStorage {
    void save(const std::string& data) override
    {
    }
    std::string load() override
    {
        return {};
    }
};

struct NODES_UI_IMGUI_API NullBasedNodeWidgetSettings
    : public NodeWidgetSettings {
    std::string widget_name;

    std::unique_ptr<NodeSystemStorage> create_storage() const override
    {
        return std::make_unique<NullStorage>();
    }

    std::string WidgetName() const override
    {
        return widget_name;
    }
};

NODES_UI_IMGUI_API std::unique_ptr<IWidget> create_node_imgui_widget(
    const NodeWidgetSettings& desc);

// Draw text inside an ax::NodeEditor canvas at the editor's current zoom.
// The canvas scales every emitted vertex by its zoom factor, so text
// rasterized at the base font size turns blurry when zoomed in. These
// helpers rasterize the glyphs at size*zoom (ImGui 1.92 dynamic fonts) and
// rescale the emitted vertices back to the canvas' unscaled local space:
// identical layout and item rects, crisp glyphs at any zoom. At zoom == 1
// they fall through to plain ImGui text. Only use them between ed::Begin()
// and ed::End().
NODES_UI_IMGUI_API void CanvasTextUnformatted(
    const char* text,
    const char* text_end = nullptr);
NODES_UI_IMGUI_API void CanvasText(const char* fmt, ...);

// Live results of the built-in canvas zoom probe, written every frame by
// the widget returned below.
struct NODES_UI_IMGUI_API CanvasZoomProbeResult {
    ImVec2 canvas_center{ -1.0f, -1.0f };  // where to aim the wheel events
    float zoom = 1.0f;
    float reference_width = -1.0f;     // node width at first measurement
    float max_width_deviation = 0.0f;  // worst |width - reference| so far
};

// Test seam living INSIDE this module: a node-editor canvas whose single
// node mirrors the shared builder flow (icon + Spring + CanvasText title +
// pin row with an InputText). blueprints is a static library, so every
// module has its own editor singleton — zoom and node geometry can only be
// driven and measured where the editor actually lives, here. The test host
// injects wheel events through ImGui IO aimed at canvas_center and reads
// the result after the window ran; node width must stay constant across
// zoom (guards both the blurry-text and the layout-leak regressions).
NODES_UI_IMGUI_API std::unique_ptr<IWidget> create_canvas_zoom_probe_widget(
    CanvasZoomProbeResult* result);

RUZINO_NAMESPACE_CLOSE_SCOPE
