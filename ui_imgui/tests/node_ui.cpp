
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <vector>

#include "../../system/tests/test_node/test_payload.hpp"
#include "GUI/window.h"
#include "blueprints/imgui_node_editor.h"
#include "blueprints/widgets.h"
#include "gtest/gtest.h"
#include "imgui.h"
#include "nodes/core/io/json.hpp"
#include "nodes/core/node_tree.hpp"
#include "nodes/system/node_system.hpp"
#include "nodes/ui/imgui.hpp"
#include "nodes/ui/node_editor_widget_base.hpp"

#ifdef __linux__
#include <cstdlib>
#endif

using namespace Ruzino;

namespace ed = Ruzino::ax::NodeEditor;

// A host diagnostic on a required node must survive a dirty frame. A second
// local execution would overwrite it with the result of the print node.
struct ExecutionProbe final : NodeGraphExecution {
    Node* target = nullptr;
    bool sync_seen = false;
    bool draw_header() override
    {
        return target != nullptr;
    }
    void sync_nodes(NodeTree& tree) override
    {
        sync_seen = ed::GetCurrentEditor() != nullptr;
        target->execution_failed = "Upstream graph failed";
        tree.SetDirty();
    }
    void request_run() override {}
};

class Widget : public IWidget {
   public:
    explicit Widget(const char* title) : title(title)
    {
    }

    bool BuildUI() override
    {
        ImGui::Begin(title.c_str());
        ImGui::Text("Hello, world!");
        ImGui::End();
        // ImGui::ShowDemoWindow();
        return true;
    }

   private:
    std::string title;
};

class CreateWindowTest : public ::testing::Test {
   protected:
    void SetUp() override
    {
        spdlog::set_level(spdlog::level::info);

        system_ = create_dynamic_loading_system();

        auto loaded = system_->load_configuration("test_nodes.json");

        system_->node_tree_descriptor()->add_socket_group_syncronization(
            { { "simulation_in", "Simulation In", PinKind::Input },
              { "simulation_in", "Simulation Out", PinKind::Output },
              { "simulation_out", "Simulation In", PinKind::Input },
              { "simulation_out", "Simulation Out", PinKind::Output } });

        ASSERT_TRUE(loaded);
        system_->init();
    }

    void TearDown() override
    {
        system_.reset();
    }
    std::shared_ptr<NodeSystem> system_;
};

TEST_F(CreateWindowTest, create_window)
{
#ifdef __linux__
    const char* display = std::getenv("DISPLAY");
    if (!display || std::string(display).empty()) {
        GTEST_SKIP() << "Skipping: no DISPLAY available (headless environment)";
    }
#endif
    Window window;

    FileBasedNodeWidgetSettings widget_desc;
    widget_desc.system = system_;
    widget_desc.json_path = "testtest.json";
    std::unique_ptr<IWidget> node_widget =
        std::move(create_node_imgui_widget(widget_desc));

    window.register_widget(std::move(node_widget));

    window.register_function_after_frame([](Window* window) {
        static int frame_count = 0;
        frame_count++;
        if (frame_count > 100) {
            window->close();
        }
    });
    window.run();
}

int main()
{
#ifdef __linux__
    const char* display = std::getenv("DISPLAY");
    if (!display || std::string(display).empty()) {
        std::cout << "Skipping: no DISPLAY available (headless environment)"
                  << std::endl;
        return 0;
    }
#endif
    std::shared_ptr<NodeSystem> system_;
    spdlog::set_level(spdlog::level::info);

    system_ = create_dynamic_loading_system();

    auto loaded = system_->load_configuration("test_nodes.json");

    system_->init();

    bool runtime_population_ok = false;

    // Graph state observed by the phase-1 regression check, declared here so
    // they outlive the Window that owns the hook capturing them by reference.
    std::vector<Node*> runtime_nodes;
    bool unknown_id_rejected = false;

    // Phase 1 is scoped so its Window (and the RHI/Glfw window behind it) is
    // fully torn down before phase 2: a still-alive first Window shares the
    // device manager, and its should-close flag would end phase 2's message
    // loop on the first iteration.
    {
        Window window;

        FileBasedNodeWidgetSettings widget_desc;
        widget_desc.system = system_;
        system_->set_node_tree_executor(create_node_tree_executor({}));
        std::filesystem::create_directories("test_output/node_ui");
        widget_desc.json_path = "test_output/node_ui/graph.json";
        auto host = std::make_shared<ExecutionProbe>();
        widget_desc.execution = host;
        LinkId test_link = 0;
        bool deletion_queued = false;
        const auto saved_link_exists = [&] {
            std::ifstream input(widget_desc.json_path);
            const auto saved = nlohmann::json::parse(input, nullptr, false);
            return saved.is_object() && saved.contains("links_info") &&
                   saved["links_info"].contains(std::to_string(test_link.Get()));
        };
        std::unique_ptr<IWidget> node_widget =
            std::move(create_node_imgui_widget(widget_desc));

        // Regression: the graph may be populated while the window runs, and
        // an unregistered id_name must fail safely instead of crashing.
        //
        // The hook fires inside the editor's ed::Begin()/ed::End() scope; it
        // only touches the NodeTree (node geometry is read via the DLL-side
        // probe in phase 2, keeping the test independent of linkage).
        auto* editor = static_cast<NodeEditorWidgetBase*>(node_widget.get());
        bool draft_isolated = false;
        int canvas_frames = 0;
        editor->nodes_drawn_hook = [&] {
            if (++canvas_frames == 20 && runtime_nodes.size() == 3)
                editor->begin_asset_draft({runtime_nodes[0]->ID});
            if (!runtime_nodes.empty())
                return;
            auto* tree = system_->get_node_tree();
            // The first ed::Begin() (frame 2) has already run LoadSettings ->
            // NodeTree::deserialize -> clear(), so add after that point.
            for (const char* id : { "add", "sub", "print" }) {
                if (auto* node = tree->add_node(id)) {
                    runtime_nodes.push_back(node);
                }
            }
            // An unknown id must be rejected (logged, nullptr), not installed
            // with a null typeinfo - that used to crash in refresh_node.
            unknown_id_rejected = tree->add_node("node_add") == nullptr;
            if (runtime_nodes.size() == 3) {
                auto* output = runtime_nodes[0]->get_output_socket("value");
                auto* input = runtime_nodes[2]->get_input_socket("info");
                if (auto* link = tree->add_link(output, input))
                    test_link = link->ID;
            }
        };

        window.register_widget(std::move(node_widget));

        // Drive the executor's global payload and force a cook every other
        // frame, so the runtime-added nodes are also cooked.
        system_->get_node_tree_executor()
            ->get_global_payload<TestGlobalPayload&>();
        window.register_function_before_frame([system_](Window* window) {
            if (system_->get_node_tree()->GetDirty()) {
                system_->get_node_tree_executor()
                    ->get_global_payload<TestGlobalPayload&>() = { false };
            }
            else {
                system_->get_node_tree_executor()
                    ->get_global_payload<TestGlobalPayload&>() = { true };
                system_->get_node_tree()->SetDirty(true);
            }
        });

        // blueprints must be a SHARED library: its "current editor"
        // singleton (like imgui's current context) has to exist once per
        // process. With a static blueprints this exe keeps its own (null)
        // copy while the widget in nodes_ui_imgui.dll sets another — the
        // 0x2E0 AV crash class. Seeing the widget's editor from here is the
        // linkage regression check.
        static bool shared_editor_seen = false;
        window.register_function_after_frame([&](Window* window) {
            static int frame_count = 0;
            ++frame_count;
            if (frame_count == 10) {
                shared_editor_seen = ed::GetCurrentEditor() != nullptr;
                if (shared_editor_seen && test_link && saved_link_exists())
                    deletion_queued = ed::DeleteLink(test_link);
            }
            if (frame_count == 35 && editor->asset_draft_tree()) {
                auto* draft = editor->asset_draft_tree();
                auto* source = runtime_nodes.front();
                auto* copy = draft->find_node(source->ID);
                if (copy && copy != source) {
                    auto* original = source->get_input_socket("value");
                    const int old_value = original->default_value_typed<int>();
                    copy->get_input_socket("value")->default_value_typed<int&>() = old_value + 1;
                    draft_isolated = original->default_value_typed<int>() == old_value;
                }
                editor->show_asset_designer();
            }
            if (frame_count == 55)
                editor->discard_asset_draft();
            if (frame_count == 80 && runtime_nodes.size() == 3)
                host->target = runtime_nodes[2];
            if (frame_count > 100) {
                window->close();
            }
        });
        window.run();

        auto* tree = system_->get_node_tree();
        const bool all_still_alive = std::all_of(
            runtime_nodes.begin(), runtime_nodes.end(), [tree](Node* node) {
                return std::any_of(
                    tree->nodes.begin(),
                    tree->nodes.end(),
                    [node](const std::unique_ptr<Node>& owned) {
                        return owned.get() == node;
                    });
            });
        runtime_population_ok = runtime_nodes.size() == 3 && all_still_alive &&
                                unknown_id_rejected && shared_editor_seen;
        const bool link_removal_saved = deletion_queued &&
                                        !tree->find_link(test_link) &&
                                        !saved_link_exists();
        const bool host_ok = host->sync_seen && all_still_alive &&
                             !tree->GetDirty() && host->target &&
                             host->target->execution_failed == "Upstream graph failed";
        runtime_population_ok &= link_removal_saved && host_ok &&
                                 draft_isolated && !editor->asset_draft_tree();
        std::cout << "[phase1] runtime_nodes=" << runtime_nodes.size()
                  << " alive=" << all_still_alive
                  << " unknown_id_rejected=" << unknown_id_rejected
                  << " shared_editor=" << shared_editor_seen
                  << " link_removal_saved=" << link_removal_saved
                  << " external_execution=" << host_ok
                  << " isolated_rda_draft=" << draft_isolated
                  << (runtime_population_ok ? "  [OK]" : "  [FAIL]")
                  << std::endl;
    }

    // Phase 2: reproduce the user's gesture — zoom out, then back in — and
    // verify node widths never deviate. The probe canvas lives inside
    // nodes_ui_imgui next to the code it exercises (CanvasText), so the
    // zoom>1 re-rasterization branch is genuinely driven; this side only
    // injects wheel events via IO and reads the results.
    static CanvasZoomProbeResult dll_probe;
    dll_probe = CanvasZoomProbeResult{};
    {
        Window window;
        window.register_widget(create_canvas_zoom_probe_widget(&dll_probe));

        window.register_function_before_frame([](Window* window) {
            auto& io = ImGui::GetIO();
            static int frame = 0;
            ++frame;
            // 10 settle frames, ~60 frames zooming out, then zoom in.
            if (frame <= 10 || dll_probe.canvas_center.x < 0.0f) {
                return;
            }
            const float wheel = frame <= 70 ? 2.0f : -2.0f;
            if (frame > 70 && dll_probe.zoom >= 3.0f) {
                return;  // zoomed far enough back in
            }
            io.AddMousePosEvent(
                dll_probe.canvas_center.x, dll_probe.canvas_center.y);
            io.AddMouseWheelEvent(0.0f, wheel);
        });
        window.register_function_after_frame([](Window* window) {
            static int frame_count = 0;
            if (++frame_count > 220) {
                window->close();
            }
        });
        window.run();
    }

    const bool zoomed_back_in = dll_probe.zoom > 1.25f;
    const bool node_geometry_stable = dll_probe.reference_width > 0.0f &&
                                      dll_probe.max_width_deviation < 1.0f;
    std::cout << "[zoom probe] zoom=" << dll_probe.zoom
              << " reference_width=" << dll_probe.reference_width
              << " max_width_deviation=" << dll_probe.max_width_deviation
              << (zoomed_back_in && node_geometry_stable ? "  [OK]"
                                                         : "  [FAIL]")
              << std::endl;

    if (!zoomed_back_in || !node_geometry_stable || !runtime_population_ok) {
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
