

#include "entt/core/type_info.hpp"
#include "RHI/interaction_trace.hpp"
#include "entt/meta/meta.hpp"
#define IMGUI_DEFINE_MATH_OPERATORS
#include <imgui_internal.h>
#include <pxr/base/gf/vec2f.h>
#include <pxr/base/gf/vec3f.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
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
#include "imgui_stdlib.h"
#include "imgui_internal.h"
#include "nodes/core/graph_asset.hpp"
#include "nodes/core/node_link.hpp"
#include "nodes/core/node_tree.hpp"
#include "nodes/core/socket.hpp"
#include "nodes/system/node_system.hpp"
#include "nodes/ui/imgui.hpp"
#include "spdlog/spdlog.h"
#include "stb_image.h"
#include "ui_imgui.hpp"

RUZINO_NAMESPACE_OPEN_SCOPE

// ---------------------------------------------------------------------------
// Zoom-crisp canvas text
//
// ax::NodeEditor's canvas post-transforms every vertex it captured while in
// local space (pos * zoom + translate in ImGuiEx::Canvas::LeaveLocalSpace),
// so text drawn at the base font size is upscaled on the GPU and looks
// blurry once zoomed in. With ImGui 1.92 dynamic fonts we can rasterize the
// same glyphs at the effective screen size and undo the scale on the
// emitted vertices, keeping layout, item rects and editor measurements in
// unscaled local units.
// ---------------------------------------------------------------------------
void CanvasTextUnformatted(const char* text, const char* text_end)
{
    // The shared editor context is available while a canvas draws.
    if (ed::GetCurrentEditor() == nullptr) {
        ImGui::TextUnformatted(text, text_end);
        return;
    }

    // Zooming out downsamples the base rasterization (no visible loss), so
    // only zooming in needs the re-rasterization path.
    const float zoom = ed::GetCurrentZoom();
    if (zoom <= 1.0f) {
        ImGui::TextUnformatted(text, text_end);
        return;
    }

    ImGuiContext& g = *ImGui::GetCurrentContext();
    ImFont* font = g.Font;
    const float base_size = g.FontSize;
    const float inv_zoom = 1.0f / zoom;

    ImDrawList* draw_list = ImGui::GetWindowDrawList();
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 base_text_size = ImGui::CalcTextSize(text, text_end);
    const unsigned int vtx_begin = draw_list->_VtxCurrentIdx;

    // Draw through the raw draw list — an ImGui::Text() call would register
    // an item at the ZOOMED size in the horizontal layout the node builder
    // runs in, making node boxes grow by the zoom factor. Raw AddText emits
    // no item; layout is submitted separately at base size below.
    const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
    ImGui::PushFont(font, base_size * zoom);
    draw_list->AddText(pos, color, text, text_end);
    ImGui::PopFont();

    // Shrink the freshly emitted vertices back to local scale around the
    // anchor: the canvas transform scales them up again on screen, so the
    // quads land exactly where the base-size text would, but sample the
    // high-resolution rasterization.
    for (unsigned int i = vtx_begin; i < draw_list->_VtxCurrentIdx; ++i) {
        ImDrawVert& v = draw_list->VtxBuffer[i];
        v.pos.x = pos.x + (v.pos.x - pos.x) * inv_zoom;
        v.pos.y = pos.y + (v.pos.y - pos.y) * inv_zoom;
    }

    // The single layout item at base metrics: advances the cursor, feeds
    // the horizontal layout / editor node measurement and provides the
    // hover rect.
    ImGui::Dummy(base_text_size);
}

void CanvasText(const char* fmt, ...)
{
    char buffer[512];
    va_list args;
    va_start(args, fmt);
    const int written =
        ImFormatStringV(buffer, IM_ARRAYSIZE(buffer), fmt, args);
    va_end(args);
    if (written <= 0) {
        return;
    }
    CanvasTextUnformatted(buffer);
}

// ---------------------------------------------------------------------------
// Built-in zoom probe (see create_canvas_zoom_probe_widget): has to live in
// this module because blueprints is a static library — the editor singleton
// it talks to is per-module, so a probe defined in a test executable would
// drive/measure a different editor than the one CanvasText consults.
// ---------------------------------------------------------------------------
namespace {
class CanvasZoomProbeWidget : public IWidget {
   public:
    explicit CanvasZoomProbeWidget(CanvasZoomProbeResult* result)
        : result_(result)
    {
        editor_ = ed::CreateEditor();
    }

    ~CanvasZoomProbeWidget() override
    {
        if (editor_) {
            ed::SetCurrentEditor(editor_);
            ed::DestroyEditor(editor_);
            ed::SetCurrentEditor(nullptr);
            editor_ = nullptr;
        }
    }

    bool BuildUI() override
    {
        const ImVec2 window_pos = ImGui::GetWindowPos();
        const ImVec2 window_size = ImGui::GetWindowSize();
        result_->canvas_center = ImVec2(
            window_pos.x + window_size.x * 0.5f,
            window_pos.y + window_size.y * 0.5f);

        ed::SetCurrentEditor(editor_);
        ed::Begin("zoom_probe_canvas", ImGui::GetContentRegionAvail());

        const NodeId probe_node(uintptr_t(1));
        const SocketID probe_pin(uintptr_t(2));

        ed::BeginNode(probe_node);
        {
            // Header row, like NodeEditorWidgetBase::BuildUI.
            ImGui::BeginHorizontal("probe_header");
            ax::Widgets::Icon(
                ImVec2(24.0f, 24.0f),
                ax::Widgets::IconType::Circle,
                true,
                ImColor(0, 255, 0, 255),
                ImColor(32, 32, 32, 255));
            ImGui::Spring(0);
            CanvasTextUnformatted("Probe Node Title");
            ImGui::Spring(1);
            ImGui::Dummy(ImVec2(0.0f, 28.0f));
            ImGui::Spring(0);
            ImGui::EndHorizontal();

            // Pin row with an editable controller, like
            // draw_socket_controllers.
            ed::BeginPin(probe_pin, ed::PinKind::Input);
            ImGui::BeginHorizontal(probe_pin.AsPointer());
            ax::Widgets::Icon(
                ImVec2(24.0f, 24.0f),
                ax::Widgets::IconType::Circle,
                true,
                ImColor(0, 255, 0, 255),
                ImColor(32, 32, 32, 255));
            ImGui::Spring(0);
            CanvasTextUnformatted("socket_value");
            ImGui::Spring(0);
            static char controller_buffer[32] = "1.0";
            ImGui::PushItemWidth(120.0f);
            ImGui::InputText(
                "##probe_ctrl", controller_buffer, sizeof(controller_buffer));
            ImGui::PopItemWidth();
            ImGui::Spring(0);
            ImGui::EndHorizontal();
            ed::EndPin();
        }
        ed::EndNode();

        result_->zoom = ed::GetCurrentZoom();
        const float width = ed::GetNodeSize(probe_node).x;
        if (width > 0.0f) {
            if (result_->reference_width < 0.0f) {
                result_->reference_width = width;
            }
            result_->max_width_deviation = std::max(
                result_->max_width_deviation,
                std::abs(width - result_->reference_width));
        }

        ed::End();
        return true;
    }

   private:
    ed::EditorContext* editor_ = nullptr;
    CanvasZoomProbeResult* result_;
};
}  // namespace

std::unique_ptr<IWidget> create_canvas_zoom_probe_widget(
    CanvasZoomProbeResult* result)
{
    return std::make_unique<CanvasZoomProbeWidget>(result);
}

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
    initialize_editor(true);
}

// Use presentation labels only for default titles. A saved custom title
// belongs to the user, even when the renderer changes its palette.
std::string node_display_name(
    const NodeTypeInfo& type,
    const NodePalette& palette)
{
    if (const auto it = palette.find(type.id_name); it != palette.end())
        return it->second.label;
    if (palette.empty() ||
        (!type.ui_name.empty() && type.ui_name != type.id_name))
        return type.ui_name;

    // An extension without a node_ui_name export falls back to its function ID.
    std::string label = type.id_name;
    bool initial = true;
    for (char& c : label) {
        if (c == '_')
            c = ' ';
        if (initial)
            c = char(std::toupper(static_cast<unsigned char>(c)));
        initial = c == ' ';
    }
    return label;
}

void show_node_help(const NodePresentation& entry, const std::string& id)
{
    // Native tooltips stay inside the viewport and do not take focus or
    // participate in pin hit-testing. Always draw outside canvas transforms.
    const float em = ImGui::GetFontSize();
    const auto* viewport = ImGui::GetWindowViewport();
    const float width = std::min(22.f * em, viewport->WorkSize.x * .85f);
    // Leave the remaining menu choices visible when there's room beside
    // the popup. At the screen edges let ImGui choose the safest direction.
    if (ImGui::GetCurrentWindow()->Flags & ImGuiWindowFlags_Popup) {
        const float x =
            ImGui::GetWindowPos().x + ImGui::GetWindowWidth() + .5f * em;
        const float y = ImGui::GetItemRectMin().y;
        const auto end = viewport->WorkPos + viewport->WorkSize;
        if (x + width + 2.f * em < end.x && y + 14.f * em < end.y)
            ImGui::SetNextWindowPos(ImVec2(x, y));
    }
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding, ImVec2(.85f * em, .7f * em));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(.5f * em, .38f * em));
    if (ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + width);
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.25f);
        ImGui::PushStyleColor(
            ImGuiCol_Text,
            ImLerp(
                ImGui::GetStyleColorVec4(ImGuiCol_Text),
                ImGui::GetStyleColorVec4(ImGuiCol_CheckMark),
                .55f));
        ImGui::TextUnformatted(entry.label.c_str());
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::Separator();
        ImGui::TextUnformatted(entry.summary.c_str());
        if (!entry.detail.empty()) {
            ImGui::PushStyleColor(
                ImGuiCol_Text,
                ImLerp(
                    ImGui::GetStyleColorVec4(ImGuiCol_Text),
                    ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled),
                    .4f));
            ImGui::TextUnformatted(entry.detail.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::TextDisabled("%s  /  %s", entry.category.c_str(), id.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    ImGui::PopStyleVar(2);
}

std::vector<Node*> NodeWidget::create_node_menu(bool cursor)
{
    const auto descriptor = tree_->get_descriptor();
    const auto& palette = node_palette(*descriptor);
    ImGui::TextUnformatted("Add Node");
    ImGui::Separator();
    if (cursor)
        ImGui::SetKeyboardFocusHere();
    if (!palette.empty())
        ImGui::SetNextItemWidth(17.f * ImGui::GetFontSize());
    ImGui::InputTextWithHint("##input", "Name or ID", &palette_search);
    ImGui::RadioButton("All", &palette_kind, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Native", &palette_kind, 1);
    ImGui::SameLine();
    ImGui::RadioButton("RDA", &palette_kind, 2);
    ImGui::Separator();

    auto normalize = [](std::string text) {
        for (auto& c : text)
            c = c == ' ' ? '_'
                         : char(std::tolower(static_cast<unsigned char>(c)));
        return text;
    };
    const auto query = normalize(palette_search);
    auto matches_query = [&](const std::string& text) {
        const auto key = normalize(text);
        // For short abbreviations require a word boundary (e.g. PT vs depth).
        for (auto pos = key.find(query); pos != std::string::npos;
             pos = key.find(query, pos + 1)) {
            if (palette.empty() || query.size() != 2 || !pos ||
                !std::isalnum(static_cast<unsigned char>(key[pos - 1])))
                return true;
        }
        return false;
    };
    struct Candidate {
        const NodeTypeInfo* type;
        const NodePresentation* help;
        std::string label;
        bool asset;
    };
    std::vector<Candidate> matches;
    for (const auto& [id, type] : descriptor->node_registry) {
        if (type.INVISIBLE || type.ui_name.empty())
            continue;
        const auto it = palette.find(id);
        const auto* help = it == palette.end() ? nullptr : &it->second;
        if (help && help->hidden)
            continue;
        const bool asset = rda::is_asset(type);
        if ((palette_kind == 1 && asset) || (palette_kind == 2 && !asset))
            continue;
        auto label = node_display_name(type, palette);
        if (!query.empty() && !matches_query(label) &&
            !matches_query(type.ui_name) && !matches_query(id) &&
            !(help && matches_query(help->category)))
            continue;
        matches.push_back({ &type, help, std::move(label), asset });
    }

    std::string selected;
    auto item = [&](const Candidate& match) {
        const auto& id = match.type->id_name;
        ImGui::PushID(id.c_str());
        const auto detail = match.asset ? "RDA " + id.substr(id.rfind("::") + 2)
                            : match.help && !query.empty()
                                ? match.help->category
                                : "";
        if (ImGui::MenuItem(match.label.c_str(), detail.c_str()))
            selected = id;
        if (match.help) {
            if (!ImGui::IsAnyMouseDown() &&
                ImGui::IsItemHovered(
                    ImGuiHoveredFlags_DelayNormal |
                    ImGuiHoveredFlags_NoSharedDelay))
                show_node_help(*match.help, id);
        }
        else if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
            ImGui::SetTooltip("%s", id.c_str());
        ImGui::PopID();
    };

    if (!palette.empty()) {
        std::stable_sort(
            matches.begin(), matches.end(), [](const auto& a, const auto& b) {
                return a.help && (!b.help || a.help->order < b.help->order);
            });
        // A pasted ID wins over a partial label match, even if a different
        // pass appears earlier in the workflow.
        if (!query.empty())
            std::stable_partition(
                matches.begin(), matches.end(), [&](const auto& m) {
                    return normalize(m.type->id_name) == query;
                });
    }
    if (matches.empty())
        ImGui::TextDisabled("No matching nodes");
    else if (palette.empty() || !query.empty() || palette_kind == 2) {
        for (const auto& match : matches)
            item(match);
    }
    else {
        // Browse in workflow order, but keep search and the RDA filter flat.
        auto category = [](const Candidate& m) -> std::string_view {
            return m.help ? m.help->category.c_str() : "Other";
        };
        for (size_t first = 0; first < matches.size();) {
            size_t end = first + 1;
            while (end < matches.size() &&
                   category(matches[first]) == category(matches[end]))
                ++end;
            if (ImGui::BeginMenu(category(matches[first]).data())) {
                for (size_t i = first; i < end; ++i)
                    item(matches[i]);
                ImGui::EndMenu();
            }
            first = end;
        }
    }
    if (selected.empty())
        return {};
    palette_search.clear();
    ImGui::CloseCurrentPopup();
    return add_node(selected);
}

std::string NodeWidget::GetWindowUniqueName()
{
    if (widget_name.empty()) {
        return "Node Editor##default";
    }
    // File-based systems pass the json path as the name. Keep the full path
    // after ## as the stable id (layout persistence, register_widget dedup)
    // but show a short display name in the title bar instead of the path.
    if (widget_name.find('/') != std::string::npos ||
        widget_name.find('\\') != std::string::npos) {
        std::filesystem::path path(widget_name);
        std::string stem = path.stem().string();
        if (stem.empty()) {
            stem = "Node Editor";
        }
        return "Node Graph: " + stem + "##" + widget_name;
    }
    return widget_name;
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
    // Unregistered id_name: NodeTree::add_node already logged it and returns
    // nullptr instead of installing a node whose typeinfo is null.
    if (!from_node) {
        return nodes;
    }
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
                if (!node) {
                    // A boundary node of the synchronization group is not
                    // registered; a half-built boundary set is unusable.
                    return {};
                }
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
        CanvasTextUnformatted(input->ui_name);
        ImGui::Spring(0);
    };

    bool changed = false;
    switch (input->type_info.alias()) {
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
            changed |= ImGui::InputText(
                widget_id, &socket_value.cast<std::string&>());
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

                RZ_UI_EVENT("ui.create_node", "id={} node={}",
                            node->ID.Get(), node->ui_name);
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
