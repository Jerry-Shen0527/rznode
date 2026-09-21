

#include "entt/core/type_info.hpp"
#include "entt/meta/meta.hpp"
#define IMGUI_DEFINE_MATH_OPERATORS
#include <imgui_internal.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec3f.h>

#include <fstream>
#include <ranges>
#include <string>

#include "RHI/rhi.hpp"
#include "blueprints/builders.h"
#include "blueprints/images.inl"
#include "blueprints/imgui_node_editor.h"
#include "blueprints/widgets.h"
#include "glm/vec2.hpp"
#include "glm/vec3.hpp"
#include "imgui.h"
#include "imgui_internal.h"
#include "nodes/core/io/json.hpp"
#include "nodes/core/node_link.hpp"
#include "nodes/core/node_tree.hpp"
#include "nodes/core/socket.hpp"
#include "nodes/system/node_system.hpp"
#include "nodes/ui/imgui.hpp"
#include "spdlog/spdlog.h"
#include "stb_image.h"
#include "ui_imgui.hpp"

RUZINO_NAMESPACE_OPEN_SCOPE
namespace ed = ax::NodeEditor;
namespace util = ax::NodeEditor::Utilities;
using namespace ax;
using ax::Widgets::IconType;

static ImRect ImGui_GetItemRect()
{
    return ImRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
}

static ImRect ImRect_Expanded(const ImRect& rect, float x, float y)
{
    auto result = rect;
    result.Min.x -= x;
    result.Min.y -= y;
    result.Max.x += x;
    result.Max.y += y;
    return result;
}

static bool Splitter(
    bool split_vertically,
    float thickness,
    float* size1,
    float* size2,
    float min_size1,
    float min_size2,
    float splitter_long_axis_size = -1.0f)
{
    using namespace ImGui;
    ImGuiContext& g = *GImGui;
    ImGuiWindow* window = g.CurrentWindow;
    ImGuiID id = window->GetID("##Splitter");
    ImRect bb;
    bb.Min = window->DC.CursorPos +
             (split_vertically ? ImVec2(*size1, 0.0f) : ImVec2(0.0f, *size1));
    bb.Max = bb.Min + CalcItemSize(
                          split_vertically
                              ? ImVec2(thickness, splitter_long_axis_size)
                              : ImVec2(splitter_long_axis_size, thickness),
                          0.0f,
                          0.0f);
    return SplitterBehavior(
        bb,
        id,
        split_vertically ? ImGuiAxis_X : ImGuiAxis_Y,
        size1,
        size2,
        min_size1,
        min_size2,
        0.0f);
}

NodeWidget::NodeWidget(const NodeWidgetSettings& desc)
    : NodeEditorWidgetBase(desc),
      system_(desc.system),
      widget_name(desc.WidgetName())
{
    NodeWidget::initialize();
}

void NodeWidget::initialize()
{
    ed::Config config;

    config.UserPointer = this;

    config.SaveSettings = [](const char* data,
                             size_t size,
                             ax::NodeEditor::SaveReasonFlags reason,
                             void* userPointer) -> bool {
        // No Navigation early-out: pan/zoom is exactly what must persist.
        // The editor only saves when no gesture is in progress, so this is
        // one write per navigation gesture, not per frame.
        auto ptr = static_cast<NodeWidget*>(userPointer);
        auto storage = ptr->storage_.get();

        auto ui_json = std::string(data + 1, size - 2);

        ptr->tree_->set_ui_settings(ui_json);

        std::string node_serialize = ptr->tree_->serialize();

        storage->save(node_serialize);
        return true;
    };

    config.LoadSettings = [](void* userPointer) {
        auto ptr = static_cast<NodeWidget*>(userPointer);
        auto storage = ptr->storage_.get();

        std::string data = storage->load();
        if (!data.empty()) {
            // Stage cleanup / schema drift can leave a malformed blob in the
            // prim custom data. NodeTree::deserialize parses with exceptions
            // enabled, and a parse_error escaping through the imgui frame
            // terminates the process — recover to an empty tree instead.
            nlohmann::json parsed = nlohmann::json::parse(data, nullptr, false);
            if (parsed.is_discarded() || !parsed.is_object()) {
                spdlog::warn(
                    "Stored node-tree JSON for editor '{}' is malformed — "
                    "starting with an empty tree",
                    ptr->GetWindowUniqueName());
                return std::string();
            }
            ptr->tree_->deserialize(data);

            // Drop view.visible_rect before handing the blob to the editor:
            // with it present, EditorContext::LoadSettings re-fits the view
            // to whatever canvas size exists on the first frame after
            // restart (degenerate while the dock layout settles), clamping
            // the zoom to an extreme. Verbatim view.scroll/zoom restores
            // exactly what was saved.
            nlohmann::json& merged = parsed;
            if (merged.contains("view") && merged["view"].is_object() &&
                merged["view"].contains("visible_rect")) {
                merged["view"].erase("visible_rect");
                data = merged.dump();
            }
        }

        return data;
    };

    m_Editor = ed::CreateEditor(&config);
}

std::vector<Node*> NodeWidget::create_node_menu(bool cursor)
{
    bool open_AddPopup = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootWindow) &&
                         ImGui::IsKeyReleased(ImGuiKey_Tab);

    auto& node_registry = tree_->get_descriptor()->node_registry;

    std::vector<Node*> nodes = {};

    static char input[32]{ "" };

    ImGui::Text("Add Node");
    ImGui::Separator();
    if (cursor)
        ImGui::SetKeyboardFocusHere();
    ImGui::InputText("##input", input, sizeof(input));
    std::string subs(input);

    for (auto&& value : node_registry) {
        auto name = value.second.ui_name;

        auto id_name = value.second.id_name;
        std::replace(subs.begin(), subs.end(), ' ', '_');

        if (subs.size() > 0) {
            ImGui::SetNextWindowSizeConstraints(
                ImVec2(250.0f, 300.0f), ImVec2(-1.0f, 500.0f));

            if (name.find(subs) != std::string::npos) {
                if (ImGui::MenuItem(name.c_str()) ||
                    (ImGui::IsItemFocused() &&
                     ImGui::IsKeyPressed(ImGuiKey_Enter))) {
                    nodes = add_node(id_name);
                    memset(input, '\0', sizeof(input));
                    ImGui::CloseCurrentPopup();
                    break;
                }
            }
        }
        else {
            ImGui::SetNextWindowSizeConstraints(
                ImVec2(100, 10), ImVec2(-1, 300));

            if (ImGui::MenuItem(name.c_str())) {
                nodes = add_node(id_name);
                break;
            }
        }
    }

    return nodes;
}

std::string NodeWidget::GetWindowUniqueName()
{
    if (!widget_name.empty()) {
        return widget_name;
    }
    return "NodeEditor##" +
           std::to_string(reinterpret_cast<uint64_t>(system_.get()));
}

const char* NodeWidget::GetWindowName()
{
    return "Node editor";
}

void NodeWidget::SetNodeSystemDirty(bool dirty)
{
    tree_->SetDirty(dirty);
}

void NodeWidget::ShowInputOrOutput(
    const NodeSocket& socket,
    const entt::meta_any& value)
{
    if (value) {
        // 若输入为int float string类型，直接显示
        // 否则检查是否可以转换为int float string
        switch (value.type().info().hash()) {
            case entt::type_hash<int>().value():
                ImGui::Text("%s: %d", socket.ui_name, value.cast<int>());
                break;
            case entt::type_hash<long long>().value():
                ImGui::Text(
                    "%s: %lld", socket.ui_name, value.cast<long long>());
                break;
            case entt::type_hash<unsigned>().value():
                ImGui::Text("%s: %u", socket.ui_name, value.cast<unsigned>());
                break;
            case entt::type_hash<unsigned long long>().value():
                ImGui::Text(
                    "%s: %llu",
                    socket.ui_name,
                    value.cast<unsigned long long>());
                break;
            case entt::type_hash<float>().value():
                ImGui::Text("%s: %f", socket.ui_name, value.cast<float>());
                break;
            case entt::type_hash<double>().value():
                ImGui::Text("%s: %f", socket.ui_name, value.cast<double>());
                break;
            case entt::type_hash<std::string>().value():
                ImGui::Text(
                    "%s: %s",
                    socket.ui_name,
                    value.cast<std::string>().c_str());
                break;
            case entt::type_hash<bool>().value():
                ImGui::Text(
                    "%s: %s",
                    socket.ui_name,
                    value.cast<bool>() ? "true" : "false");
                break;
            case entt::type_hash<char>().value():
                ImGui::Text("%s: %c", socket.ui_name, value.cast<char>());
                break;
            case entt::type_hash<unsigned char>().value():
                ImGui::Text(
                    "%s: %u", socket.ui_name, value.cast<unsigned char>());
                break;
            case entt::type_hash<short>().value():
                ImGui::Text("%s: %d", socket.ui_name, value.cast<short>());
                break;
            case entt::type_hash<unsigned short>().value():
                ImGui::Text(
                    "%s: %u", socket.ui_name, value.cast<unsigned short>());
                break;
            default: {
                ImGui::Text(
                    "%s: %s (%s)",
                    socket.ui_name,
                    "Unknown Type",
                    value.type().info().name().data());
            }
        }
    }
    else {
        ImGui::Text("%s: %s", socket.ui_name, "Not Executed");
    }
}

std::vector<Node*> NodeWidget::add_node(const std::string& id_name)
{
    std::vector<Node*> nodes;

    auto from_node = tree_->add_node(id_name.c_str());
    nodes.push_back(from_node);

    auto synchronization =
        system_->node_tree_descriptor()->require_syncronization(id_name);

    if (!synchronization.empty()) {
        assert(synchronization.size() > 1);
        std::map<std::string, Node*> related_node_created;
        related_node_created[id_name] = from_node;
        for (auto& group : synchronization) {
            auto node_name = std::get<0>(group);

            if (related_node_created.find(node_name) ==
                related_node_created.end()) {
                auto node = tree_->add_node(node_name.c_str());
                nodes.push_back(node);
                related_node_created[node_name] = node;
            }
        }

        for (auto it1 = synchronization.begin(); it1 != synchronization.end();
             ++it1) {
            for (auto it2 = std::next(it1); it2 != synchronization.end();
                 ++it2) {
                auto& [nodeName1, groupName1, groupKind1] = *it1;
                auto& [nodeName2, groupName2, groupKind2] = *it2;
                auto* from_node = related_node_created[nodeName1];
                auto* to_node = related_node_created[nodeName2];
                auto* from_group =
                    from_node->find_socket_group(groupName1, groupKind1);
                auto* to_group =
                    to_node->find_socket_group(groupName2, groupKind2);
                from_group->add_sync_group(to_group);
            }
        }
    }

    if (nodes.size() == 2) {
        nodes[0]->paired_node = nodes[1];
        nodes[1]->paired_node = nodes[0];
    }

    return nodes;
}

bool NodeWidget::BuildUI()
{
    if (first_draw) {
        first_draw = false;
        return true;
    }

    // if (ed::GetSelectedObjectCount() > 0) {
    //     Splitter(true, 4.0f, &leftPaneWidth, &rightPaneWidth, 50.0f, 50.0f);
    //     ShowLeftPane(leftPaneWidth - 4.0f);
    //     ImGui::SameLine(0.0f, 12.0f);
    // }
    return NodeEditorWidgetBase::BuildUI();
}
void NodeWidget::ShowLeftPane(float paneWidth)
{
    auto& io = ImGui::GetIO();

    std::vector<NodeId> selectedNodes;
    std::vector<LinkId> selectedLinks;
    selectedNodes.resize(ed::GetSelectedObjectCount());
    selectedLinks.resize(ed::GetSelectedObjectCount());

    int nodeCount = ed::GetSelectedNodes(
        selectedNodes.data(), static_cast<int>(selectedNodes.size()));
    int linkCount = ed::GetSelectedLinks(
        selectedLinks.data(), static_cast<int>(selectedLinks.size()));

    selectedNodes.resize(nodeCount);
    selectedLinks.resize(linkCount);
    ImGui::BeginChild("Selection", ImVec2(paneWidth, 0));

    ImGui::Text(
        "FPS: %.2f (%.2gms)",
        io.Framerate,
        io.Framerate ? 1000.0f / io.Framerate : 0.0f);

    paneWidth = ImGui::GetContentRegionAvail().x;

    ImGui::BeginHorizontal("Style Editor", ImVec2(paneWidth, 0));
    ImGui::Spring(0.0f, 0.0f);
    if (ImGui::Button("Zoom to Content"))
        ed::NavigateToContent();
    ImGui::Spring(0.0f);
    if (ImGui::Button("Show Flow")) {
        for (auto& link : tree_->links)
            ed::Flow(link->ID);
    }
    ImGui::Spring();
    ImGui::EndHorizontal();
    ImGui::GetWindowDrawList()->AddRectFilled(
        ImGui::GetCursorScreenPos(),
        ImGui::GetCursorScreenPos() +
            ImVec2(paneWidth, ImGui::GetTextLineHeight()),
        ImColor(ImGui::GetStyle().Colors[ImGuiCol_HeaderActive]),
        ImGui::GetTextLineHeight() * 0.25f);
    ImGui::Spacing();
    ImGui::SameLine();
    ImGui::TextUnformatted("Nodes");
    ImGui::Indent();
    for (auto& node : tree_->nodes) {
        ImGui::PushID(node->ID.AsPointer());
        auto start = ImGui::GetCursorScreenPos();

        if (const auto progress = GetTouchProgress(node->ID)) {
            ImGui::GetWindowDrawList()->AddLine(
                start + ImVec2(-8, 0),
                start + ImVec2(-8, ImGui::GetTextLineHeight()),
                IM_COL32(255, 0, 0, 255 - (int)(255 * progress)),
                4.0f);
        }

        bool isSelected =
            std::find(selectedNodes.begin(), selectedNodes.end(), node->ID) !=
            selectedNodes.end();
        ImGui::SetNextItemAllowOverlap();
        if (ImGui::Selectable(
                (node->ui_name + "##" +
                 std::to_string(
                     reinterpret_cast<uintptr_t>(node->ID.AsPointer())))
                    .c_str(),
                &isSelected)) {
            if (io.KeyCtrl) {
                if (isSelected)
                    ed::SelectNode(node->ID, true);
                else
                    ed::DeselectNode(node->ID);
            }
            else
                ed::SelectNode(node->ID, false);

            ed::NavigateToSelection();
        }
        ImGui::PopID();
    }
    ImGui::Unindent();

    static int changeCount = 0;

    ImGui::GetWindowDrawList()->AddRectFilled(
        ImGui::GetCursorScreenPos(),
        ImGui::GetCursorScreenPos() +
            ImVec2(paneWidth, ImGui::GetTextLineHeight()),
        ImColor(ImGui::GetStyle().Colors[ImGuiCol_HeaderActive]),
        ImGui::GetTextLineHeight() * 0.25f);
    ImGui::Spacing();
    ImGui::SameLine();
    ImGui::TextUnformatted("Selection");

    ImGui::Indent();
    auto* executor = system_->get_node_tree_executor();
    for (int i = 0; i < nodeCount; ++i) {
        ImGui::Text("Node (%p)", selectedNodes[i].AsPointer());
        auto node = tree_->find_node(selectedNodes[i]);
        auto input = node->get_inputs();
        auto output = node->get_outputs();
        ImGui::Text("Inputs:");
        ImGui::Indent();
        for (auto& in : input) {
            if (auto* value_ptr = executor->get_socket_value(in)) {
                ShowInputOrOutput(*in, *value_ptr);
            }
            else {
                ShowInputOrOutput(*in, entt::meta_any{});
            }
        }
        ImGui::Unindent();
        ImGui::Text("Outputs:");
        ImGui::Indent();
        for (auto& out : output) {
            if (auto* value_ptr = executor->get_socket_value(out)) {
                ShowInputOrOutput(*out, *value_ptr);
            }
            else {
                ShowInputOrOutput(*out, entt::meta_any{});
            }
        }
        ImGui::Unindent();
        if (node->override_left_pane_info)
            node->override_left_pane_info();
    }

    for (int i = 0; i < linkCount; ++i)
        ImGui::Text("Link (%p)", selectedLinks[i].AsPointer());
    ImGui::Unindent();

    if (ImGui::IsKeyPressed(ImGuiKey_Z))
        for (auto& link : tree_->links)
            ed::Flow(link->ID);

    if (ed::HasSelectionChanged())
        ++changeCount;

    ImGui::GetWindowDrawList()->AddRectFilled(
        ImGui::GetCursorScreenPos(),
        ImGui::GetCursorScreenPos() +
            ImVec2(paneWidth, ImGui::GetTextLineHeight()),
        ImColor(ImGui::GetStyle().Colors[ImGuiCol_HeaderActive]),
        ImGui::GetTextLineHeight() * 0.25f);
    ImGui::Spacing();
    ImGui::SameLine();
    ImGui::TextUnformatted("Node Tree Info");

    ImGui::EndChild();
}

float NodeWidget::GetTouchProgress(NodeId id)
{
    auto it = m_NodeTouchTime.find(id);
    if (it != m_NodeTouchTime.end() && it->second > 0.0f)
        return (m_TouchTime - it->second) / m_TouchTime;
    else
        return 0.0f;
}
bool NodeWidget::draw_socket_controllers(NodeSocket* input)
{
    if (input->socket_group) {
        return false;
    }

    // Pre-format the identifier once to avoid repeated string operations
    thread_local char widget_id[128];
    snprintf(
        widget_id,
        sizeof(widget_id),
        "%s##%u",
        input->ui_name,
        (unsigned int)input->ID.Get());

    // A declaration may omit default_val/min/max (e.g. optional inputs whose
    // default is computed in node code, or object sockets). dataField then
    // holds empty meta_anys, and casting an empty entt::meta_any dereferences
    // null in release builds (NDEBUG disables the ENTT_ASSERT). Such sockets
    // fall back to a plain label instead of an edit widget.
    auto& socket_value = input->dataField.value;
    auto& socket_min = input->dataField.min;
    auto& socket_max = input->dataField.max;
    auto draw_plain_label = [&]() {
        ImGui::TextUnformatted(input->ui_name);
        ImGui::Spring(0);
    };

    bool changed = false;
    switch (input->type_info.id()) {
        default: draw_plain_label(); break;
        case entt::type_hash<int>().value():
            if (!socket_value || !socket_min || !socket_max) {
                draw_plain_label();
                break;
            }
            changed |= ImGui::SliderInt(
                widget_id,
                &socket_value.cast<int&>(),
                socket_min.cast<int>(),
                socket_max.cast<int>());
            break;

        case entt::type_hash<float>().value():
            if (!socket_value || !socket_min || !socket_max) {
                draw_plain_label();
                break;
            }
            changed |= ImGui::SliderFloat(
                widget_id,
                &socket_value.cast<float&>(),
                socket_min.cast<float>(),
                socket_max.cast<float>());
            break;

        case entt::type_hash<std::string>().value():
            if (!socket_value) {
                draw_plain_label();
                break;
            }
            socket_value.cast<std::string&>().resize(255);
            changed |= ImGui::InputText(
                widget_id, socket_value.cast<std::string&>().data(), 255);
            break;
        case entt::type_hash<bool>().value():
            if (!socket_value) {
                draw_plain_label();
                break;
            }
            changed |= ImGui::Checkbox(widget_id, &socket_value.cast<bool&>());
            break;
        case entt::type_hash<pxr::GfVec2f>().value(): {
            if (!socket_value || !socket_min || !socket_max) {
                draw_plain_label();
                break;
            }
            auto& vec = input->dataField.value.cast<pxr::GfVec2f&>();
            auto min_vec = input->dataField.min.cast<pxr::GfVec2f>();
            auto max_vec = input->dataField.max.cast<pxr::GfVec2f>();

            thread_local char x_id[128], y_id[128];
            auto id_val = input->ID.Get();
            snprintf(x_id, sizeof(x_id), "##%u_x", (unsigned int)id_val);
            snprintf(y_id, sizeof(y_id), "##%u_y", (unsigned int)id_val);

            changed |=
                ImGui::SliderFloat(x_id, &vec[0], min_vec[0], max_vec[0]);
            changed |=
                ImGui::SliderFloat(y_id, &vec[1], min_vec[1], max_vec[1]);
            ImGui::Text("%s", input->ui_name);
            break;
        }
        case entt::type_hash<pxr::GfVec3f>().value(): {
            if (!socket_value || !socket_min || !socket_max) {
                draw_plain_label();
                break;
            }
            auto& vec = input->dataField.value.cast<pxr::GfVec3f&>();
            auto min_vec = input->dataField.min.cast<pxr::GfVec3f>();
            auto max_vec = input->dataField.max.cast<pxr::GfVec3f>();

            thread_local char x_id[128], y_id[128], z_id[128];
            auto id_val = input->ID.Get();
            snprintf(x_id, sizeof(x_id), "##%u_x", (unsigned int)id_val);
            snprintf(y_id, sizeof(y_id), "##%u_y", (unsigned int)id_val);
            snprintf(z_id, sizeof(z_id), "##%u_z", (unsigned int)id_val);

            changed |=
                ImGui::SliderFloat(x_id, &vec[0], min_vec[0], max_vec[0]);
            changed |=
                ImGui::SliderFloat(y_id, &vec[1], min_vec[1], max_vec[1]);
            changed |=
                ImGui::SliderFloat(z_id, &vec[2], min_vec[2], max_vec[2]);
            ImGui::Text("%s", input->ui_name);
            break;
        }
        case entt::type_hash<glm::vec2>().value(): {
            if (!socket_value || !socket_min || !socket_max) {
                draw_plain_label();
                break;
            }
            auto& vec = input->dataField.value.cast<glm::vec2&>();
            auto min_vec = input->dataField.min.cast<glm::vec2>();
            auto max_vec = input->dataField.max.cast<glm::vec2>();

            thread_local char x_id[128], y_id[128];
            auto id_val = input->ID.Get();
            snprintf(x_id, sizeof(x_id), "##%u_x", (unsigned int)id_val);
            snprintf(y_id, sizeof(y_id), "##%u_y", (unsigned int)id_val);

            changed |=
                ImGui::SliderFloat(x_id, &vec[0], min_vec[0], max_vec[0]);
            changed |=
                ImGui::SliderFloat(y_id, &vec[1], min_vec[1], max_vec[1]);
            ImGui::Text("%s", input->ui_name);
            break;
        }
        case entt::type_hash<glm::vec3>().value(): {
            if (!socket_value || !socket_min || !socket_max) {
                draw_plain_label();
                break;
            }
            auto& vec = input->dataField.value.cast<glm::vec3&>();
            auto min_vec = input->dataField.min.cast<glm::vec3>();
            auto max_vec = input->dataField.max.cast<glm::vec3>();

            thread_local char x_id[128], y_id[128], z_id[128];
            auto id_val = input->ID.Get();
            snprintf(x_id, sizeof(x_id), "##%u_x", (unsigned int)id_val);
            snprintf(y_id, sizeof(y_id), "##%u_y", (unsigned int)id_val);
            snprintf(z_id, sizeof(z_id), "##%u_z", (unsigned int)id_val);

            changed |=
                ImGui::SliderFloat(x_id, &vec[0], min_vec[0], max_vec[0]);
            changed |=
                ImGui::SliderFloat(y_id, &vec[1], min_vec[1], max_vec[1]);
            changed |=
                ImGui::SliderFloat(z_id, &vec[2], min_vec[2], max_vec[2]);
            ImGui::Text("%s", input->ui_name);
            break;
        }
    }
    return changed;
}

void NodeWidget::create_new_node(ImVec2 openPopupPosition)
{
    if (ImGui::BeginPopup("Create New Node")) {
        if (!location_remembered) {
            newNodePostion = openPopupPosition;
            location_remembered = true;
        }

        std::vector<Node*> nodes =
            create_node_menu(create_new_node_search_cursor);
        create_new_node_search_cursor = false;
        // ImGui::Separator();
        // if (ImGui::MenuItem("Comment"))
        //     node = SpawnComment();
        for (auto node : nodes)
            if (node) {
                location_remembered = false;
                createNewNode = false;
                tree_->SetDirty();

                ed::SetNodePosition(node->ID, newNodePostion);

                newNodePostion += ImVec2(200, 0);

                if (auto startPin = newNodeLinkPin) {
                    auto& pins = startPin->in_out == PinKind::Input
                                     ? node->get_outputs()
                                     : node->get_inputs();

                    for (auto& pin : pins) {
                        if (tree_->can_create_link(startPin, pin)) {
                            auto endPin = pin;

                            tree_->add_link(startPin->ID, endPin->ID);

                            break;
                        }
                    }
                }

                newNodeLinkPin = nullptr;
            }

        ImGui::EndPopup();
    }
    else
        createNewNode = false;
}

ImGuiWindowFlags NodeWidget::GetWindowFlag()
{
    return ImGuiWindowFlags_NoScrollbar;
}

NodeWidgetSettings::NodeWidgetSettings()
{
}

struct NodeSystemFileStorage : public NodeSystemStorage {
    explicit NodeSystemFileStorage(const std::filesystem::path& json_path)
        : json_path_(json_path)
    {
    }

    void save(const std::string& data) override
    {
        // Create parent directory if it doesn't exist
        auto parent_path = json_path_.parent_path();
        if (!parent_path.empty() && !std::filesystem::exists(parent_path)) {
            std::filesystem::create_directories(parent_path);
        }

        std::ofstream file(json_path_);
        file << data;
    }

    std::string load() override
    {
        std::ifstream file(json_path_);
        if (!file) {
            return std::string();
        }

        std::string data;
        file.seekg(0, std::ios_base::end);
        auto size = static_cast<size_t>(file.tellg());
        file.seekg(0, std::ios_base::beg);

        data.reserve(size);
        data.assign(
            std::istreambuf_iterator<char>(file),
            std::istreambuf_iterator<char>());

        return data;
    }

    std::filesystem::path json_path_;
};

std::unique_ptr<NodeSystemStorage> FileBasedNodeWidgetSettings::create_storage()
    const
{
    return std::make_unique<NodeSystemFileStorage>(json_path);
}

std::string FileBasedNodeWidgetSettings::WidgetName() const
{
    return json_path.string();
}

std::unique_ptr<IWidget> create_node_imgui_widget(
    const NodeWidgetSettings& desc)
{
    return std::make_unique<NodeWidget>(desc);
}

RUZINO_NAMESPACE_CLOSE_SCOPE
