#pragma once
// Private contents of the RDA editor, drawn in the owning graph widget.
// The canvas is a real NodeWidget with its own editor context and tree.
// Never save to the scene or execute draft nodes against live frame data.
#include <algorithm>
#include <filesystem>

#include "imgui_stdlib.h"
#include "nodes/core/graph_asset.hpp"
#include "nodes/core/io/json.hpp"
#include "ui_imgui.hpp"

RUZINO_NAMESPACE_OPEN_SCOPE
struct NodeEditorWidgetBase::AssetDraft {
    using Json = nlohmann::json;
    struct Canvas final : NodeWidget {
        Canvas(const NodeWidgetSettings& settings, NodeTree& body)
            : NodeWidget(settings)
        {
            tree_ = &body;
        }
        void execute_tree(Node*) override
        {
        }
        NodeTreeExecutor* get_executor() override
        {
            return nullptr;
        }
        void draw()
        {
            auto* previous = ed::GetCurrentEditor();
            ed::SetCurrentEditor(m_Editor);
            NodeEditorWidgetBase::BuildUI();
            ed::SetCurrentEditor(previous);
        }
    };
    Json doc;
    Json preview = Json::object();
    std::unique_ptr<rda::Edit> edit;
    std::unique_ptr<NodeTree> body;
    std::unique_ptr<Canvas> canvas;
    std::string directory = "rda/local", file, error, message, preset_name;
    bool packed = false, save_as = false, initialized = false;
    int frames = 0;
    bool show_designer = false;

    static Json value(NodeSocket& p)
    {
        Json data;
        p.Serialize(data);
        return data.begin().value().value("value", Json());
    }
    static bool control(const char* title, const Json& item, Json& v)
    {
        const bool ranged = item.contains("min") && item.contains("max") &&
                            item.at("min") < item.at("max");
        auto widget = item.value("widget", "auto");
        if (v.is_boolean())
            return ImGui::Checkbox(title, &v.get_ref<bool&>());
        if (v.is_string())
            return ImGui::InputText(title, &v.get_ref<std::string&>());
        if (v.is_number_integer()) {
            int x = v.get<int>();
            int lo = item.value("min", 0), hi = item.value("max", 0);
            bool changed = ranged && widget == "slider"
                               ? ImGui::SliderInt(title, &x, lo, hi)
                               : ImGui::DragInt(title, &x, 1.f, lo, hi);
            if (changed)
                v = x;
            return changed;
        }
        if (v.is_number_float()) {
            float x = v.get<float>();
            float lo = item.value("min", 0.f), hi = item.value("max", 0.f);
            bool changed = ranged && widget == "slider"
                               ? ImGui::SliderFloat(title, &x, lo, hi)
                               : ImGui::DragFloat(title, &x, 0.01f, lo, hi);
            if (changed)
                v = x;
            return changed;
        }
        if (v.is_array() && v.size() >= 2 && v.size() <= 4) {
            auto vec = v.get<std::vector<float>>();
            bool changed =
                widget == "color" && vec.size() >= 3
                    ? (vec.size() == 3 ? ImGui::ColorEdit3(title, vec.data())
                                       : ImGui::ColorEdit4(title, vec.data()))
                    : ImGui::DragScalarN(
                          title,
                          ImGuiDataType_Float,
                          vec.data(),
                          int(vec.size()),
                          0.01f);
            if (changed)
                v = vec;
            return changed;
        }
        ImGui::TextDisabled("%s  (socket)", title);
        return false;
    }

    // Both the runtime inspector and designer preview consume the same schema.
    template<class Draw>
    static void panel(const Json& doc, Draw draw)
    {
        const auto& inputs = doc.at("interface").at("inputs");
        std::vector<const Json*> ordered;
        for (const auto& item : inputs)
            ordered.push_back(&item);
        std::stable_sort(ordered.begin(), ordered.end(), [](auto a, auto b) {
            return a->value("order", 0) < b->value("order", 0);
        });
        std::vector<std::string> groups;
        for (auto p : ordered) {
            auto g = p->value("group", "");
            if (std::find(groups.begin(), groups.end(), g) == groups.end())
                groups.push_back(g);
        }
        for (const auto& group : groups) {
            if (!group.empty())
                ImGui::SeparatorText(group.c_str());
            for (auto p : ordered) {
                if (p->value("group", "") != group)
                    continue;
                auto key = p->at("name").get<std::string>();
                auto title = p->value("label", "");
                if (title.empty())
                    title = key;
                ImGui::PushID(key.c_str());
                draw(key, title, *p);
                const auto tip = p->value("help", "");
                if (!tip.empty())
                    ImGui::SetItemTooltip("%s", tip.c_str());
                ImGui::PopID();
            }
        }
    }

    static bool parameters(Node& node, const Json& doc)
    {
        bool changed = false;
        panel(doc, [&](auto& key, auto& title, const Json& item) {
            auto* p = node.get_input_socket(key.c_str());
            auto v = value(*p);
            ImGui::BeginDisabled(!p->directly_linked_links.empty());
            ImGui::SetNextItemWidth(165);
            if (control(title.c_str(), item, v)) {
                try {
                    rda::set_parameter(node, key, v);
                    changed = true;
                }
                catch (const std::exception& ex) {
                    spdlog::warn("{}", ex.what());
                }
            }
            ImGui::EndDisabled();
        });
        return changed;
    }

    AssetDraft()
    {
        if (auto* path = std::getenv("RZ_RDA_PATH"); path && *path)
            directory = path;
    }
    AssetDraft(
        NodeTree& tree,
        NodeSystem& owner,
        const std::vector<NodeId>& ids)
        : AssetDraft()
    {
        std::string system = "geometry";
        for (auto& config : owner.get_loaded_configs()) {
            auto stem = std::filesystem::path(config).stem().string();
            if (stem.ends_with("_nodes")) {
                system = stem.substr(0, stem.size() - 6);
                break;
            }
        }
        try {
            std::vector<unsigned> selection;
            for (auto id : ids)
                selection.push_back(id.Get());
            doc = rda::capture(tree, selection);
            auto& m = doc["manifest"];
            m["id"] = "local::new_node::1.0";
            m["label"] = "New Node";
            m["system"] = system;
            for (auto id : ids) {
                auto* n = tree.find_node(id);
                if (!n || n->is_node_group())
                    continue;
                position(*n, ed::GetNodePosition(id));
            }
        }
        catch (const std::exception& e) {
            error = e.what();
        }
    }
    AssetDraft(NodeTree& tree, Json definition, const Json& source, bool fork)
        : AssetDraft()
    {
        try {
            if (fork) {
                doc = std::move(definition);
                auto id = doc.at("manifest").at("id").get<std::string>();
                doc["manifest"]["id"] =
                    "local::" +
                    id.substr(
                        id.find("::") + 2, id.rfind("::") - id.find("::") - 2) +
                    "_copy::1.0";
            }
            else {
                file = source.at("path").get<std::string>();
                edit = std::make_unique<rda::Edit>(
                    tree.get_descriptor(),
                    file,
                    "Ruzino editor",
                    source.at("revision").get<std::string>());
                doc = edit->document();
            }
        }
        catch (const std::exception& e) {
            error = e.what();
        }
    }
    void position(Node& n, ImVec2 xy)
    {
        auto key = std::to_string(n.ID.Get());
        doc["layout"]["nodes"]["node:" + key]["location"] = { { "x", xy.x },
                                                              { "y", xy.y } };
        doc["layout"]["labels"][key] = n.ui_name;
    }
    void initialize(NodeEditorWidgetBase& parent)
    {
        auto reg = parent.tree_->get_descriptor();
        body = std::make_unique<NodeTree>(reg);
        body->deserialize(rda::editable_graph(reg, doc));
        NullBasedNodeWidgetSettings settings;
        settings.system = parent.system_;
        settings.widget_name = "Definition";
        auto* previous = ed::GetCurrentEditor();
        canvas = std::make_unique<Canvas>(settings, *body);
        ed::SetCurrentEditor(previous);
        canvas->nodes_drawn_hook = [this] {
            auto& layout = doc["layout"];
            size_t i = 0;
            for (auto& n : body->nodes) {
                if (n->typeinfo->INVISIBLE)
                    continue;
                auto key = std::to_string(n->ID.Get());
                if (frames == 0) {
                    ImVec2 point((i % 4) * 340.f, (i / 4) * 260.f);
                    if (layout.contains("nodes") &&
                        layout["nodes"].contains("node:" + key)) {
                        auto& loc = layout["nodes"]["node:" + key]["location"];
                        if (loc.is_object())
                            point = { loc.value("x", point.x),
                                      loc.value("y", point.y) };
                    }
                    if (layout.contains("labels") &&
                        layout["labels"].contains(key))
                        n->ui_name = layout["labels"][key].get<std::string>();
                    ed::SetNodePosition(n->ID, point);
                }
                position(*n, ed::GetNodePosition(n->ID));
                ++i;
            }
            if (frames == 1)
                ed::NavigateToContent(0.f);
            ++frames;
        };
    }
    // Refresh only the body. Keep stable public names and multi-target
    // bindings.
    void capture()
    {
        std::vector<unsigned> ids;
        for (auto& n : body->nodes)
            if (!n->typeinfo->INVISIBLE)
                ids.push_back(n->ID.Get());
        auto current = rda::capture(*body, ids);
        doc["graph"] = std::move(current["graph"]);
        doc["manifest"]["dependencies"] = current["manifest"]["dependencies"];
        auto& layout = doc["layout"];
        for (auto key : { "nodes", "labels" }) {
            if (!layout.contains(key))
                continue;
            auto& entries = layout[key].get_ref<Json::object_t&>();
            std::erase_if(entries, [&](const auto& entry) {
                auto id = entry.first;
                if (id.starts_with("node:"))
                    id.erase(0, 5);
                return !doc["graph"]["nodes_info"].contains(id);
            });
        }
    }
    static std::string& field(Json& item, const char* key)
    {
        if (!item.contains(key))
            item[key] = "";
        return item[key].get_ref<std::string&>();
    }
    Json initial(const Json& p)
    {
        auto& address = p.at("targets").at(0);
        auto* n = body->find_node(NodeId(address.at(0).get<unsigned>()));
        if (n)
            for (auto* s : n->get_inputs())
                if (s->identifier == address.at(1).get<std::string>())
                    return value(*s);
        return nullptr;
    }
    void design(Json& item)
    {
        ImGui::InputText("Label", &field(item, "label"));
        ImGui::InputText("Group", &field(item, "group"));
        ImGui::InputText("Help", &field(item, "help"));
        int order = item.value("order", 0);
        if (ImGui::InputInt("Order", &order))
            item["order"] = order;
        auto model = initial(item);
        if (model.is_null())
            return;
        auto current = item.value("default", model);
        if (control("Default", Json::object(), current))
            item["default"] = current;
        if (item.contains("default") && ImGui::SmallButton("Use graph default"))
            item.erase("default");
        std::vector<const char*> options = { "auto" };
        if (model.is_number()) {
            options.push_back("drag");
            options.push_back("slider");
        }
        else if (model.is_array() && model.size() >= 3)
            options.push_back("color");
        else if (model.is_boolean())
            options.push_back("checkbox");
        else if (model.is_string())
            options.push_back("text");
        if (ImGui::BeginCombo("Widget", item.value("widget", "auto").c_str())) {
            for (auto w : options)
                if (ImGui::Selectable(w)) {
                    item["widget"] = w;
                    if (std::string_view(w) == "slider" &&
                        !item.contains("min")) {
                        if (model.is_number_integer()) {
                            item["min"] = std::min(0, current.get<int>());
                            item["max"] = std::max(1, current.get<int>());
                        }
                        else {
                            item["min"] = std::min(0.f, current.get<float>());
                            item["max"] = std::max(1.f, current.get<float>());
                        }
                    }
                }
            ImGui::EndCombo();
        }
        if (item.contains("min")) {
            control("Minimum", Json::object(), item["min"]);
            control("Maximum", Json::object(), item["max"]);
            if (item.value("widget", "auto") != "slider" &&
                ImGui::SmallButton("Remove range")) {
                item.erase("min");
                item.erase("max");
            }
        }
    }
    void ports(bool input)
    {
        const char* key = input ? "inputs" : "outputs";
        ImGui::PushID(key);
        ImGui::SeparatorText(input ? "Inputs" : "Outputs");
        auto& list = doc["interface"][key];
        body->ensure_topology_cache();
        std::vector<Json> available;
        for (auto& n : body->nodes) {
            if (n->typeinfo->INVISIBLE)
                continue;
            for (auto* p : input ? n->get_inputs() : n->get_outputs()) {
                if (p->is_placeholder() ||
                    (input && !p->directly_linked_links.empty()))
                    continue;
                Json address = Json::array({ n->ID.Get(), p->identifier });
                bool used = false;
                for (auto& item : list) {
                    if (!input)
                        used |= item["source"] == address;
                    else
                        for (auto& target : item["targets"])
                            used |= target == address;
                }
                if (!used)
                    available.push_back(address);
            }
        }
        auto pick = [&](const char* action, auto add) {
            if (!ImGui::BeginCombo(action, "Choose socket"))
                return;
            for (auto& address : available) {
                auto* n = body->find_node(NodeId(address[0].get<unsigned>()));
                auto caption = n->ui_name + "  " + address.dump();
                if (ImGui::Selectable(caption.c_str()))
                    add(address);
            }
            ImGui::EndCombo();
        };
        pick("Expose", [&](const Json& address) {
            Json item = { { "name", address.at(1) } };
            if (input)
                item["targets"] = Json::array({ address });
            else
                item["source"] = address;
            list.push_back(item);
        });
        int remove = -1;
        for (int i = 0; i < int(list.size()); ++i) {
            ImGui::PushID(i);
            auto& p = list.at(i);
            auto& name = field(p, "name");
            if (ImGui::TreeNodeEx(
                    "port",
                    ImGuiTreeNodeFlags_SpanAvailWidth,
                    "%s",
                    name.c_str())) {
                auto old = name;
                if (ImGui::InputText("Socket ID", &name)) {
                    for (auto& preset : doc["presets"])
                        if (preset.contains(old) && input &&
                            !preset.contains(name)) {
                            preset[name] = preset.at(old);
                            preset.erase(old);
                        }
                }
                if (input) {
                    auto& targets = p["targets"];
                    int drop = -1;
                    for (int j = 0; j < int(targets.size()); ++j) {
                        ImGui::PushID(j);
                        ImGui::TextUnformatted(targets[j].dump().c_str());
                        pick("Rebind", [&](const Json& address) {
                            targets[j] = address;
                            preview.erase(name);
                        });
                        if (targets.size() > 1) {
                            ImGui::SameLine();
                            if (ImGui::SmallButton("Unbind"))
                                drop = j;
                        }
                        ImGui::PopID();
                    }
                    if (drop >= 0)
                        targets.erase(drop);
                    pick("Also drive", [&](const Json& address) {
                        targets.push_back(address);
                    });
                    design(p);
                }
                else {
                    ImGui::TextUnformatted(p["source"].dump().c_str());
                    pick("Rebind", [&](const Json& address) {
                        p["source"] = address;
                    });
                }
                if (ImGui::SmallButton("Keep internal"))
                    remove = i;
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
        if (remove >= 0) {
            if (input)
                for (auto& preset : doc["presets"])
                    preset.erase(list[remove]["name"].get<std::string>());
            list.erase(remove);
        }
        ImGui::PopID();
    }

    void designer()
    {
        ImGui::BeginChild(
            "Bindings", ImVec2(ImGui::GetContentRegionAvail().x * 0.52f, 0));
        ports(true);
        ports(false);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("Preview");
        ImGui::SeparatorText("Live preview");
        if (ImGui::SmallButton("Reset preview"))
            preview = Json::object();
        Json snapshot = Json::object();
        panel(doc, [&](auto& key, auto& title, const Json& item) {
            auto v = item.value("default", initial(item));
            if (preview.contains(key))
                v = preview[key];
            if (control(title.c_str(), item, v))
                preview[key] = v;
            if (!v.is_null())
                snapshot[key] = v;
        });
        ImGui::SeparatorText("Presets");
        ImGui::InputText("Preset name", &preset_name);
        if (ImGui::Button("Store preview") && !preset_name.empty())
            doc["presets"][preset_name] = snapshot;
        std::string drop;
        for (auto& [name, data] : doc["presets"].items()) {
            ImGui::PushID(name.c_str());
            if (ImGui::SmallButton("Delete"))
                drop = name;
            ImGui::SameLine();
            if (ImGui::Selectable(name.c_str())) {
                preview = data;
                preset_name = name;
            }
            ImGui::PopID();
        }
        if (!drop.empty())
            doc["presets"].erase(drop);
        ImGui::EndChild();
    }
    bool draw(NodeEditorWidgetBase& parent)
    {
        if (ImGui::Button(edit ? "Discard and lock" : "Cancel"))
            return true;
        if (!initialized && !doc.is_null()) {
            initialized = true;
            try {
                initialize(parent);
            }
            catch (const std::exception& e) {
                error = e.what();
                canvas.reset();
            }
        }
        if (!canvas) {
            ImGui::TextWrapped("%s", error.c_str());
            return false;
        }
        auto& m = doc["manifest"];
        auto reg = body->get_descriptor();
        auto& id = field(m, "id");
        ImGui::SameLine();
        bool validate = ImGui::Button("Validate");
        ImGui::SameLine();
        bool publish = ImGui::Button(
            edit && !save_as ? "Save definition and lock"
                             : "Publish and register");
        if (edit) {
            ImGui::SameLine();
            ImGui::Checkbox("Save as new version", &save_as);
        }
        if (validate || publish) {
            try {
                capture();
                rda::validate(reg, doc, edit && !save_as);
                if (publish) {
                    if (edit && !save_as)
                        edit->commit(doc);
                    else {
                        auto stem = id;
                        for (auto pos = stem.find("::");
                             pos != std::string::npos;
                             pos = stem.find("::"))
                            stem.replace(pos, 2, ".");
                        auto target =
                            std::filesystem::path(directory) / (stem + ".rda");
                        rda::publish(reg, target.string(), doc, packed);
                    }
                    parent.tree_->SetDirty();
                    return true;
                }
                error.clear();
                message = "Validated";
            }
            catch (const std::exception& e) {
                error = e.what();
            }
        }
        if (!error.empty())
            ImGui::TextWrapped("%s", error.c_str());
        else if (!message.empty())
            ImGui::TextDisabled("%s", message.c_str());
        if (ImGui::BeginTabBar("RDA workspace")) {
            if (ImGui::BeginTabItem("Definition graph")) {
                ImGui::BeginChild("Draft graph");
                canvas->draw();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            auto select = show_designer ? ImGuiTabItemFlags_SetSelected : 0;
            show_designer = false;
            if (ImGui::BeginTabItem("Parameter designer", nullptr, select)) {
                designer();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Publish")) {
                ImGui::BeginDisabled(edit && !save_as);
                ImGui::InputText("Type ID", &id);
                ImGui::InputText("System", &field(m, "system"));
                ImGui::EndDisabled();
                ImGui::InputText("Label", &field(m, "label"));
                if (!edit || save_as) {
                    ImGui::InputText("Library", &directory);
                    ImGui::Checkbox("Packed file", &packed);
                }
                else
                    ImGui::TextWrapped("Editing %s", file.c_str());
                ImGui::TextWrapped(
                    "To change socket IDs, types or count, publish a new "
                    "version.");
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        return false;
    }
};
RUZINO_NAMESPACE_CLOSE_SCOPE
