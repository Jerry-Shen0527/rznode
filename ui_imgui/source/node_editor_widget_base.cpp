#include "nodes/ui/node_editor_widget_base.hpp"
#include "RHI/interaction_trace.hpp"

#include "entt/core/type_info.hpp"
#include "entt/meta/meta.hpp"
#include "nodes/ui/imgui.hpp"
#define IMGUI_DEFINE_MATH_OPERATORS
#include <imgui_internal.h>
#include <spdlog/spdlog.h>

#include <cstring>
#include <fstream>
#include <string>

#include "RHI/rhi.hpp"
#include "blueprints/builders.h"
#include "blueprints/images.inl"
#include "blueprints/imgui_node_editor.h"
#include "blueprints/widgets.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "nodes/core/io/json.hpp"
#include "nodes/core/graph_asset.hpp"
#include "imgui_stdlib.h"
#include <filesystem>
#include "nodes/core/node_link.hpp"
#include "nodes/core/node_tree.hpp"
#include "nodes/core/socket.hpp"
#include "nodes/system/node_system.hpp"
#include "nodes/ui/imgui.hpp"
#include "stb_image.h"
#include "ui_imgui.hpp"

#include "asset_editor.hpp"

RUZINO_NAMESPACE_OPEN_SCOPE

void NodeEditorWidgetBase::begin_asset_draft(const std::vector<NodeId>& selection)
{
    if (!asset_draft_)
        asset_draft_ = std::make_unique<AssetDraft>(*tree_, *system_, selection);
}

NodeTree* NodeEditorWidgetBase::asset_draft_tree() const
{
    return asset_draft_ ? asset_draft_->body.get() : nullptr;
}

void NodeEditorWidgetBase::show_asset_designer()
{
    if (asset_draft_)
        asset_draft_->show_designer = true;
}

void NodeEditorWidgetBase::discard_asset_draft()
{
    asset_draft_.reset();
}

NodeEditorWidgetBase::NodeEditorWidgetBase(const NodeWidgetSettings& desc)
    : system_(desc.system),  // Keep the system alive
      tree_(desc.system->get_node_tree()),
      storage_(desc.create_storage()),
      execution_(desc.execution)
{
    m_HeaderBackground =
        LoadTexture(BlueprintBackground, sizeof(BlueprintBackground));

    NodeEditorWidgetBase::initialize();
}

NodeEditorWidgetBase::~NodeEditorWidgetBase()
{
    if (m_Editor)
        ed::DestroyEditor(m_Editor);
}

void NodeEditorWidgetBase::initialize_editor(bool restore_graph)
{
    restore_graph_ = restore_graph;
    ed::Config config;
    config.SettingsFile = nullptr;
    config.UserPointer = this;
    config.SaveSettings = [](const char* data, size_t size, ed::SaveReasonFlags, void* user) {
        auto& widget = *static_cast<NodeEditorWidgetBase*>(user);
        widget.tree_->set_ui_settings(std::string(data, size));
        ui_trace::Scope save("ui.graph_save");
        widget.storage_->save(widget.tree_->serialize());
        widget.pending_graph_save_ = false;
        return true;
    };
    config.LoadSettings = [](char* destination, void* user) -> size_t {
        auto& widget = *static_cast<NodeEditorWidgetBase*>(user);
        if (destination) {
            const auto size = widget.layout_to_load_.size();
            std::memcpy(destination, widget.layout_to_load_.data(), size);
            widget.layout_to_load_.clear();
            return size;
        }

        // Upstream first asks for the byte count, then copies that snapshot.
        const auto data = widget.storage_->load();
        if (data.empty())
            return 0;
        auto layout = nlohmann::json::parse(data, nullptr, false);
        if (!layout.is_object()) {
            spdlog::warn("Ignoring malformed settings for '{}'", widget.GetWindowUniqueName());
            return 0;
        }
        if (widget.restore_graph_)
            widget.tree_->deserialize(data);
        layout.erase("nodes_info");
        layout.erase("links_info");
        layout.erase("sockets_info");
        // The first canvas size may still be settling. Restore scroll and zoom
        // verbatim instead of making the editor refit the last visible bounds.
        if (layout.contains("view") && layout["view"].is_object())
            layout["view"].erase("visible_rect");
        widget.layout_to_load_ = layout.dump();
        widget.tree_->set_ui_settings(widget.layout_to_load_);
        return widget.layout_to_load_.size();
    };
    m_Editor = ed::CreateEditor(&config);
}

bool NodeEditorWidgetBase::Begin()
{
    auto res = IWidget::Begin();
    if (res) {
        auto& io = ImGui::GetIO();

        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        ed::SetCurrentEditor(m_Editor);
    }

    return res;
}
bool NodeEditorWidgetBase::BuildUI()
{
    const auto& palette = node_palette(*tree_->get_descriptor());
    const auto generation = rda::refresh(tree_->get_descriptor());
    if (asset_generation_ != generation) {
        if (asset_generation_ && rda::generation(*tree_) > asset_generation_)
            tree_->SetDirty();
        asset_generation_ = generation;
    }
    if (asset_draft_) {
        if (asset_draft_->draw(*this))
            asset_draft_.reset();
        return true;
    }
    const bool external = execution_ && execution_->draw_header();
    ed::Begin(GetWindowUniqueName().c_str(), ImGui::GetContentRegionAvail());
    if (external) {
        tree_->ensure_topology_cache();
        execution_->sync_nodes(*tree_);
    }
    const auto initial_revision = tree_->topology_revision();
    auto* executor = external ? nullptr : get_executor();
    std::string hovered_execution_error;
    {
        auto cursorTopLeft = ImGui::GetCursorScreenPos();

        util::BlueprintNodeBuilder builder(
            reinterpret_cast<ImTextureID>(m_HeaderBackground.Get()),
            m_HeaderBackground->getDesc().width,
            m_HeaderBackground->getDesc().height);

        for (auto&& node : tree_->nodes) {
            if (node->typeinfo->INVISIBLE) {
                continue;
            }

            constexpr auto isSimple = false;

            builder.Begin(node->ID);
            if constexpr (!isSimple) {
                ImColor color;
                memcpy(&color, node->Color, sizeof(ImColor));
                if (node->MISSING_INPUT) {
                    color = ImColor(255, 206, 69, 255);
                }
                if (!node->REQUIRED) {
                    color = ImColor(18, 15, 16, 255);
                }

                if (!node->execution_failed.empty() &&
                    !(external && node->MISSING_INPUT)) {
                    color = ImColor(118, 53, 47, 255);
                }
                builder.Header(color);
                ImGui::Spring(0);
                const auto& type = *node->typeinfo;
                if (!palette.empty() && (node->ui_name == type.ui_name ||
                                         node->ui_name == type.id_name ||
                                         node->ui_name.empty()))
                    CanvasTextUnformatted(node_display_name(type, palette).c_str());
                else
                    CanvasTextUnformatted(node->ui_name.c_str());
                if (!node->execution_failed.empty()) {
                    ImGui::Spring(0);
                    CanvasTextUnformatted("!");
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal)) {
                        hovered_execution_error = node->execution_failed;
                    }
                }
                ImGui::Spring(1);
                ImGui::Dummy(ImVec2(0, 28));
                ImGui::Spring(0);
                builder.EndHeader();
            }

            for (auto& input : node->get_inputs()) {
                auto alpha = ImGui::GetStyle().Alpha;
                if (newLinkPin && !tree_->can_create_link(newLinkPin, input) &&
                    input != newLinkPin)
                    alpha = alpha * (48.0f / 255.0f);

                builder.Input(input->ID);
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);

                DrawPinIcon(
                    *input, tree_->is_pin_linked(input), (int)(alpha * 255));
                ImGui::Spring(0);

                if (tree_->is_pin_linked(input)) {
                    CanvasTextUnformatted(input->ui_name);
                    ImGui::Spring(0);
                }
                else {
                    ImGui::PushItemWidth(120.0f);
                    if (draw_socket_controllers(input)) {
                        RZ_UI_EVENT("ui.socket",
                                    "node={} id={} input={} pin={}",
                                    node->ui_name, node->ID.Get(),
                                    input->ui_name, input->ID.Get());
                        tree_->SetDirty();
                        pending_graph_save_ |= external;
                        // Notify executor that socket value changed
                        if (executor) {
                            executor->notify_socket_dirty(input);
                        }
                    }
                    ImGui::PopItemWidth();
                    ImGui::Spring(0);
                }

                ImGui::PopStyleVar();
                builder.EndInput();
            }

            for (auto& output : node->get_outputs()) {
                auto alpha = ImGui::GetStyle().Alpha;
                if (newLinkPin && !tree_->can_create_link(newLinkPin, output) &&
                    output != newLinkPin)
                    alpha = alpha * (48.0f / 255.0f);

                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
                builder.Output(output->ID);

                ImGui::Spring(0);
                CanvasTextUnformatted(output->ui_name);
                ImGui::Spring(0);
                DrawPinIcon(
                    *output, tree_->is_pin_linked(output), (int)(alpha * 255));
                ImGui::PopStyleVar();

                builder.EndOutput();
            }

            builder.End();
        }

        // Inside ed::Begin/End with all nodes drawn: the one point where
        // external observers (tests) can safely query node geometry.
        if (nodes_drawn_hook) {
            nodes_drawn_hook();
        }

        connectLinks();

        if (!createNewNode) {
            if (ed::BeginCreate(ImColor(255, 255, 255), 2.0f)) {
                auto showLabel = [](const char* label, ImColor color) {
                    ImGui::SetCursorPosY(
                        ImGui::GetCursorPosY() - ImGui::GetTextLineHeight());
                    auto size = ImGui::CalcTextSize(label);

                    auto padding = ImGui::GetStyle().FramePadding;
                    auto spacing = ImGui::GetStyle().ItemSpacing;

                    ImGui::SetCursorPos(
                        ImGui::GetCursorPos() + ImVec2(spacing.x, -spacing.y));

                    auto rectMin = ImGui::GetCursorScreenPos() - padding;
                    auto rectMax = ImGui::GetCursorScreenPos() + size + padding;

                    auto drawList = ImGui::GetWindowDrawList();
                    drawList->AddRectFilled(
                        rectMin, rectMax, color, size.y * 0.15f);
                    ImGui::TextUnformatted(label);
                };

                SocketID startPinId = 0, endPinId = 0;
                if (ed::QueryNewLink(&startPinId, &endPinId)) {
                    auto startPin = tree_->find_pin(startPinId);
                    auto endPin = tree_->find_pin(endPinId);

                    newLinkPin = startPin ? startPin : endPin;

                    if (startPin && endPin) {
                        if (tree_->can_create_link(startPin, endPin)) {
                            showLabel(
                                "+ Create Link", ImColor(32, 45, 32, 180));
                            // imgui >= 1.92: the label was drawn inside the
                            // node-editor suspended flow, so the trailing
                            // TextUnformatted did not clear the IsSetPos flag
                            // from the SetCursorPos calls above; submit one
                            // real item so the boundary check sees a clean
                            // item state (avoids the end-of-frame
                            // "extend window/parent boundaries" error).
                            ImGui::Dummy(ImVec2(0.0f, 0.0f));
                            if (ed::AcceptNewItem(
                                    ImColor(128, 255, 128), 4.0f)) {
                                RZ_UI_EVENT("ui.link",
                                            "pin={} to={}", startPinId.Get(),
                                            endPinId.Get());
                                pending_graph_save_ |=
                                    tree_->add_link(startPinId, endPinId) != nullptr;

                                // Mark the receiving node (and downstream) as
                                // dirty The upstream nodes remain clean and can
                                // use cache
                                if (executor) {
                                    // Find the input socket (receiving end)
                                    NodeSocket* input_socket = nullptr;
                                    if (startPin->in_out == PinKind::Input) {
                                        input_socket = startPin;
                                    }
                                    else if (endPin->in_out == PinKind::Input) {
                                        input_socket = endPin;
                                    }

                                    if (input_socket) {
                                        executor->notify_socket_dirty(
                                            input_socket);
                                    }
                                }
                            }
                        }
                    }
                }

                SocketID pinId = 0;
                if (ed::QueryNewNode(&pinId)) {
                    newLinkPin = tree_->find_pin(pinId);
                    if (newLinkPin) {
                        showLabel("+ Create Node", ImColor(32, 45, 32, 180));
                        ImGui::Dummy(ImVec2(0.0f, 0.0f));  // see +Create Link
                    }

                    if (ed::AcceptNewItem()) {
                        createNewNode = true;
                        newNodeLinkPin = tree_->find_pin(pinId);
                        newLinkPin = nullptr;
                        ed::Suspend();
                        create_new_node_search_cursor = true;
                        ImGui::OpenPopup("Create New Node");
                        ed::Resume();
                    }
                }
            }
            else
                newLinkPin = nullptr;

            ed::EndCreate();

            if (ed::BeginDelete()) {
                NodeId nodeId = 0;
                while (ed::QueryDeletedNode(&nodeId)) {
                    if (ed::AcceptDeletedItem()) {
                        auto id = std::find_if(
                            tree_->nodes.begin(),
                            tree_->nodes.end(),
                            [nodeId](auto& node) {
                                return node->ID == nodeId;
                            });
                        if (id != tree_->nodes.end()) {
                            RZ_UI_EVENT("ui.delete_node", "id={} node={}",
                                        nodeId.Get(), (*id)->ui_name);
                            tree_->delete_node(nodeId);
                        }
                    }
                }

                LinkId linkId = 0;
                while (ed::QueryDeletedLink(&linkId)) {
                    if (ed::AcceptDeletedItem()) {
                        // Find the link before deleting to get the input socket
                        auto* link = tree_->find_link(linkId);
                        Node* affected_node = nullptr;
                        if (link) {
                            pending_graph_save_ = true;
                            // The receiving end is the input socket
                            if (link->to_sock &&
                                link->to_sock->in_out == PinKind::Input) {
                                affected_node = link->to_sock->node;
                            }
                        }

                        RZ_UI_EVENT("ui.unlink", "id={}", linkId.Get());
                        tree_->delete_link(linkId);

                        // Mark the node that lost its input connection as dirty
                        // We notify the node (not socket) because the socket
                        // might have been removed from the node during
                        // delete_link if it was part of a SocketGroup
                        if (affected_node && executor) {
                            executor->notify_node_dirty(affected_node);
                        }
                    }
                }

                // tree_->trigger_refresh_topology();
            }
            ed::EndDelete();
        }

        ImGui::SetCursorScreenPos(cursorTopLeft);
    }

    auto openPopupPosition = ImGui::GetMousePos();

    std::vector<NodeId> selectedNodes;
    selectedNodes.resize(ed::GetSelectedObjectCount());

    int nodeCount = ed::GetSelectedNodes(
        selectedNodes.data(), static_cast<int>(selectedNodes.size()));
    selectedNodes.resize(nodeCount);

    ed::Suspend();
    if (!hovered_execution_error.empty() && ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        ImGui::TextUnformatted(hovered_execution_error.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    if (ed::ShowNodeContextMenu(&contextNodeId))
        ImGui::OpenPopup("Node Context Menu");
    else if (ed::ShowPinContextMenu(&contextPinId))
        ImGui::OpenPopup("Pin Context Menu");
    else if (ed::ShowLinkContextMenu(&contextLinkId))
        ImGui::OpenPopup("Link Context Menu");
    else if (ed::ShowBackgroundContextMenu()) {
        ImGui::OpenPopup("Create New Node");
        create_new_node_search_cursor = true;
        newNodeLinkPin = nullptr;
    }

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8, 8));
    if (ImGui::BeginPopup("Node Context Menu")) {
        auto node = tree_->find_node(contextNodeId);

        ImGui::TextUnformatted("Node Context Menu");
        ImGui::Separator();
        if (node) {
            ImGui::Text("ID: %p", node->ID.AsPointer());
            ImGui::Text("Inputs: %d", (int)node->get_inputs().size());
            ImGui::Text("Outputs: %d", (int)node->get_outputs().size());
        }
        else
            ImGui::Text("Unknown node: %p", contextNodeId.AsPointer());
        ImGui::Separator();
        if (ImGui::MenuItem(external ? "Run Graph" : "Run")) {
            RZ_UI_EVENT("ui.run_node", "id={}", contextNodeId.Get());
            if (external)
                execution_->request_run();
            else
                execute_tree(node);
        }
        if (node && execution_ && execution_->draw_node_menu(*tree_, *node)) {
            tree_->SetDirty();
            pending_graph_save_ = true;
        }
        if (node && ImGui::MenuItem("Publish as RDA...")) {
            if (std::find(
                    selectedNodes.begin(),
                    selectedNodes.end(),
                    contextNodeId) == selectedNodes.end())
                selectedNodes = { contextNodeId };
            begin_asset_draft(selectedNodes);
        }
        if (node && node->typeinfo->id_name.find("::") != std::string::npos) {
            const auto definition = rda::definition(*node);
            if (!definition.is_null()) {
                ImGui::TextDisabled("%s", node->typeinfo->id_name.c_str());
                auto sources = rda::status(tree_->get_descriptor());
                auto& source = sources[node->typeinfo->id_name];
                if (ImGui::BeginMenu("Parameters")) {
                    if (AssetDraft::parameters(*node, definition)) {
                        tree_->SetDirty();
                        pending_graph_save_ = true;
                        if (executor)
                            executor->notify_node_dirty(node);
                    }
                    ImGui::EndMenu();
                }
                if (source.is_object()) {
                    auto author = source.value("editing", "");
                    auto error = source.value("error", "");
                    auto path = source.value("path", "");
                    if (!error.empty())
                        ImGui::TextWrapped("%s", error.c_str());
                    if (!author.empty())
                        ImGui::TextDisabled("Editing: %s", author.c_str());
                    const bool builtin =
                        std::filesystem::path(path).generic_string().find(
                            "/rda/builtin/") != std::string::npos;
                    if (ImGui::MenuItem(
                            "Edit definition...",
                            nullptr,
                            false,
                            author.empty() && !builtin))
                        asset_draft_ = std::make_unique<AssetDraft>(
                            *tree_, definition, source, false);
                    ImGui::SetItemTooltip("%s", path.c_str());
                }
                if (ImGui::MenuItem("Fork definition..."))
                    asset_draft_ = std::make_unique<AssetDraft>(
                        *tree_, definition, source, true);
                const auto& presets = definition.at("presets");
                if (!presets.empty() && ImGui::BeginMenu("Apply preset")) {
                    for (auto& [name, values] : presets.items()) {
                        if (ImGui::MenuItem(name.c_str())) {
                            rda::preset(*node, name);
                            if (executor)
                                executor->notify_node_dirty(node);
                            tree_->SetDirty();
                            pending_graph_save_ = true;
                        }
                    }
                    ImGui::EndMenu();
                }
                if (ImGui::MenuItem("Expand to local nodes")) {
                    auto pos = ed::GetNodePosition(node->ID);
                    try {
                        auto children = rda::expand(*tree_, *node);
                        node = nullptr;
                        ed::ClearSelection();
                        const auto& layout = definition.at("layout");
                        size_t i = 0;
                        ImVec2 origin;
                        for (auto& [id, entry] :
                             definition.at("graph").at("nodes_info").items()) {
                            if (i >= children.size())
                                break;
                            auto* child = children[i];
                            ImVec2 xy((i % 4) * 340.f, (i / 4) * 260.f);
                            if (layout.contains("nodes") &&
                                layout.at("nodes").contains("node:" + id)) {
                                auto& loc = layout.at("nodes")
                                                .at("node:" + id)
                                                .at("location");
                                xy = ImVec2(
                                    loc.at("x").get<float>(),
                                    loc.at("y").get<float>());
                            }
                            if (layout.contains("labels") &&
                                layout.at("labels").contains(id))
                                child->ui_name = layout.at("labels")
                                                     .at(id)
                                                     .get<std::string>();
                            if (!i++)
                                origin = xy;
                            ed::SetNodePosition(child->ID, pos + xy - origin);
                            ed::SelectNode(child->ID, true);
                        }
                        tree_->SetDirty();
                        pending_graph_save_ = true;
                    }
                    catch (const std::exception& e) {
                        node = nullptr;
                        spdlog::error("Expand RDA: {}", e.what());
                    }
                }
            }
        }
        if (node && node->is_node_group())
            if (ImGui::MenuItem("UnGroup")) {
                if (node) {
                    ed::DeleteNode(node->ID);
                    tree_->ungroup(node);
                }
            }

        if (selectedNodes.size() > 1)
            if (ImGui::MenuItem("Group")) {
                auto group_node = tree_->group_up(selectedNodes);
                if (group_node) {
                    tree_->SetDirty();
                    ed::SetNodePosition(group_node->ID, openPopupPosition);
                }
            }

        if (ImGui::MenuItem("Delete"))
            ed::DeleteNode(contextNodeId);
        ImGui::EndPopup();
    }


    if (ImGui::BeginPopup("Pin Context Menu")) {
        auto pin = tree_->find_pin(contextPinId);

        ImGui::TextUnformatted("Pin Context Menu");
        ImGui::Separator();
        if (pin) {
            ImGui::Text("ID: %p", pin->ID.AsPointer());
            if (pin->node)
                ImGui::Text("Node: %p", pin->node->ID.AsPointer());
            else
                ImGui::Text("Node: %s", "<none>");
        }
        else
            ImGui::Text("Unknown pin: %p", contextPinId.AsPointer());

        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("Link Context Menu")) {
        auto link = tree_->find_link(contextLinkId);

        ImGui::TextUnformatted("Link Context Menu");
        ImGui::Separator();
        if (link) {
            ImGui::Text("ID: %p", link->ID.AsPointer());
            ImGui::Text("From: %p", link->StartPinID.AsPointer());
            ImGui::Text("To: %p", link->EndPinID.AsPointer());
        }
        else
            ImGui::Text("Unknown link: %p", contextLinkId.AsPointer());
        ImGui::Separator();
        if (ImGui::MenuItem("Delete"))
            ed::DeleteLink(contextLinkId);
        ImGui::EndPopup();
    }

    create_new_node(openPopupPosition);

    // Allow derived classes to handle custom popups in suspended context
    handle_suspended_popups();

    ImGui::PopStyleVar();
    ed::Resume();

    // imgui >= 1.92: context-menu / create-item actions reposition the
    // window cursor onto the mouse (SetUserContext) without submitting an
    // item. When the click lands past the content extent, IsSetPos stays
    // set with cursor beyond CursorMaxPos and the end-of-frame boundary
    // check asserts. Submit a zero-size item to clear the flag.
    ImGui::Dummy(ImVec2(0.0f, 0.0f));

    if (external && tree_->topology_revision() != initial_revision)
        pending_graph_save_ = true;
    ed::End();
    // The editor resolves the frontmost node and its pins in End(). Use
    // window-local state so switching canvases never inherits a hover delay.
    if (!palette.empty() && hovered_execution_error.empty() &&
        ed::GetHoveredNode() && !ed::GetHoveredPin() && !ed::GetHoveredLink() &&
        !newLinkPin && !createNewNode && !ImGui::IsAnyMouseDown() &&
        !ImGui::IsAnyItemActive() && ImGui::IsWindowHovered() &&
        !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup)) {
        const auto id = ed::GetHoveredNode();
        auto* state = ImGui::GetStateStorage();
        const auto last = ImGui::GetID("##help_frame");
        const auto target = ImGui::GetID("##help_node");
        const auto since = ImGui::GetID("##help_start");
        const int frame = ImGui::GetFrameCount();
        const float now = float(ImGui::GetTime());
        if (state->GetInt(last, -1) != frame - 1 ||
            state->GetVoidPtr(target) != id.AsPointer()) {
            state->SetVoidPtr(target, id.AsPointer());
            state->SetFloat(since, now);
        }
        state->SetInt(last, frame);
        if (now - state->GetFloat(since) >= ImGui::GetStyle().HoverDelayNormal) {
            if (auto* node = tree_->find_node(id)) {
                const auto it = palette.find(node->typeinfo->id_name);
                if (it != palette.end())
                    show_node_help(it->second, it->first);
            }
        }
    }
    // A socket or link edit can leave the layout unchanged. Flush it before
    // the host's next tick even if the layout callback did not fire.
    if (pending_graph_save_) {
        ui_trace::Scope save("ui.graph_save");
        storage_->save(tree_->serialize());
        pending_graph_save_ = false;
    }

    if (external) {
        tree_->SetDirty(false);
        return true;
    }
    ui_trace::Scope execute("ui.graph_execute");
    execute_tree(nullptr);

    return true;
}

void NodeEditorWidgetBase::connectLinks()
{
    for (std::unique_ptr<NodeLink>& link : tree_->links) {
        auto type = link->from_sock->type_info;
        if (!type)
            type = link->to_sock->type_info;

        ImColor color = GetIconColor(type);

        auto linkId = link->ID;
        auto startPin = link->StartPinID;
        auto endPin = link->EndPinID;

        // If there is an invisible node after the link, use the first as
        // the id for the ui link
        if (link->nextLink) {
            endPin = link->nextLink->to_sock->ID;
        }

        ed::Link(linkId, startPin, endPin, color, 2.0f);
    }
}

ImColor NodeEditorWidgetBase::GetIconColor(SocketType type)
{
    // Use a simple hash of the type pointer for faster computation
    if (!type)
        return ImColor(64);
    uint32_t hash = type.info().hash();

    // Map hash to hue [0, 360)
    float hue = static_cast<float>(hash % 360);

    // Pre-calculated HSV to RGB conversion for common hue ranges
    // Using fixed saturation=0.8, value=0.9
    constexpr float s = 0.8f;
    constexpr float v = 0.9f;
    constexpr float c = v * s;  // 0.72f
    constexpr float m = v - c;  // 0.18f

    float h_prime = hue / 60.0f;
    int h_int = static_cast<int>(h_prime);
    float f = h_prime - h_int;
    float x = c * (1.0f - fabsf(fmodf(h_prime, 2.0f) - 1.0f));

    float r1, g1, b1;
    switch (h_int) {
        case 0:
            r1 = c;
            g1 = x;
            b1 = 0;
            break;
        case 1:
            r1 = x;
            g1 = c;
            b1 = 0;
            break;
        case 2:
            r1 = 0;
            g1 = c;
            b1 = x;
            break;
        case 3:
            r1 = 0;
            g1 = x;
            b1 = c;
            break;
        case 4:
            r1 = x;
            g1 = 0;
            b1 = c;
            break;
        default:
            r1 = c;
            g1 = 0;
            b1 = x;
            break;
    }

    int r = static_cast<int>((r1 + m) * 255.0f);
    int g = static_cast<int>((g1 + m) * 255.0f);
    int b = static_cast<int>((b1 + m) * 255.0f);

    return ImColor(r, g, b);
}

void NodeEditorWidgetBase::DrawPinIcon(
    const NodeSocket& pin,
    bool connected,
    int alpha)
{
    IconType iconType;

    ImColor color = GetIconColor(pin.type_info);

    if (!pin.type_info) {
        if (pin.directly_linked_sockets.size() > 0) {
            color = GetIconColor(pin.directly_linked_sockets[0]->type_info);
        }
    }

    color.Value.w = alpha / 255.0f;
    iconType = IconType::Circle;

    Widgets::Icon(
        ImVec2(
            static_cast<float>(m_PinIconSize),
            static_cast<float>(m_PinIconSize)),
        iconType,
        connected,
        color,
        ImColor(32, 32, 32, alpha));
}

nvrhi::TextureHandle NodeEditorWidgetBase::LoadTexture(
    const unsigned char* data,
    size_t buffer_size)
{
    int width = 0, height = 0, component = 0;
    if (auto loaded_data = stbi_load_from_memory(
            data, buffer_size, &width, &height, &component, 4)) {
        nvrhi::TextureDesc desc;
        desc.width = width;
        desc.height = height;
        desc.format = nvrhi::Format::RGBA8_UNORM;
        desc.isRenderTarget = false;
        desc.isUAV = false;
        desc.initialState = nvrhi::ResourceStates::ShaderResource;
        desc.keepInitialState = true;

        auto [texture, _] = RHI::load_texture(desc, loaded_data);
        stbi_image_free(loaded_data);
        return texture;
    }
    else
        return nullptr;
}

RUZINO_NAMESPACE_CLOSE_SCOPE
