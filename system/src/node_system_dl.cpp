#include "nodes/system/node_system_dl.hpp"
#include "nodes/system/node_palette.hpp"

#include <spdlog/spdlog.h>

#include <fstream>
#include <iostream>
#include <nodes/core/io/json.hpp>
#include <nodes/core/def/node_diff.hpp>
#include <nodes/core/graph_asset.hpp>
#include <stdexcept>
#include <string>
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif
RUZINO_NAMESPACE_OPEN_SCOPE

DynamicLibraryLoader::DynamicLibraryLoader(const std::string& libraryName)
{
#ifdef _WIN32
    // Use LoadLibraryEx with LOAD_LIBRARY_SEARCH_DEFAULT_DIRS so the loader
    // searches the app dir + AddDllDirectory() dirs (set by the Python host
    // via os.add_dll_directory) + system dirs. A bare LoadLibrary() ignores
    // AddDllDirectory() dirs once any have been registered, which breaks
    // plugin loading from a Python process whose cwd != the binaries dir.
    handle = LoadLibraryExA(
        libraryName.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!handle) {
        // Fall back to the default search (app dir + PATH + cwd) in case the
        // process never registered any AddDllDirectory dir.
        handle = LoadLibraryA(libraryName.c_str());
    }
    if (!handle) {
        throw std::runtime_error("Failed to load library: " + libraryName);
    }
#else
    handle = dlopen(libraryName.c_str(), RTLD_LAZY);
    if (!handle) {
        handle = dlopen(("lib" + libraryName).c_str(), RTLD_LAZY);
        if (!handle)
            throw std::runtime_error("Failed to load library: " + libraryName);
    }
#endif
}

DynamicLibraryLoader::~DynamicLibraryLoader()
{
    // Intentionally not closing the library handle (FreeLibrary/dlclose).
    // During process exit, global/static destruction order is undefined.
    // Closing a library whose globals are already being destroyed causes
    // segfaults. The OS reclaims all resources when the process exits.
}

std::shared_ptr<NodeTreeDescriptor>
NodeDynamicLoadingSystem::node_tree_descriptor()
{
    return descriptor;
}

namespace {
// Keep the optional data with this registry, without changing plugin ABI.
struct DynamicDescriptor final : NodeTreeDescriptor {
    NodePalette palette;
};
}  // namespace

const NodePalette& node_palette(const NodeTreeDescriptor& descriptor)
{
    static const NodePalette empty;
    const auto* dynamic = dynamic_cast<const DynamicDescriptor*>(&descriptor);
    return dynamic ? dynamic->palette : empty;
}

NodeDynamicLoadingSystem::NodeDynamicLoadingSystem()
{
    descriptor = std::make_shared<DynamicDescriptor>();
}

NodeDynamicLoadingSystem::~NodeDynamicLoadingSystem()
{
    descriptor = {};
    this->node_tree.reset();
    this->node_tree_executor.reset();

    this->node_libraries.clear();
}

bool NodeDynamicLoadingSystem::load_configuration(
    const std::string& config_file_path_str)
{
    std::filesystem::path config_file_path(config_file_path_str);
    nlohmann::json j;

    std::filesystem::path abs_path;

    if (config_file_path.is_absolute()) {
        abs_path = config_file_path;
    }
    else {
        // Resolve a relative config path against the current working directory
        // first (e.g. when driven from a Python host whose cwd is the binaries
        // directory), then fall back to the executable's directory (the native
        // binary case where cwd may differ). The original behavior relied only
        // on the executable directory, which broke when the process was a
        // Python interpreter (python.exe) living outside Binaries/.
        abs_path = std::filesystem::absolute(config_file_path);
        if (!std::filesystem::exists(abs_path)) {
            std::filesystem::path executable_path;
#ifdef _WIN32
            char path[MAX_PATH];
            GetModuleFileNameA(NULL, path, MAX_PATH);
            executable_path = std::filesystem::path(path).parent_path();
#else
            char path[PATH_MAX];
            ssize_t count = readlink("/proc/self/exe", path, PATH_MAX);
            if (count != -1) {
                path[count] = '\0';
                executable_path = std::filesystem::path(path).parent_path();
            }
#endif
            if (!executable_path.empty()) {
                abs_path = executable_path / config_file_path;
            }
        }
    }
    abs_path = abs_path.lexically_normal();
    std::ifstream config_file(abs_path);
    if (!config_file.is_open()) {
        throw std::runtime_error(
            "Failed to open configuration file: " + config_file_path.string());
    }

    config_file >> j;
    config_file.close();

    // Store the config file name (just the filename, not full path)
    loaded_config_files.push_back(config_file_path.filename().string());

    auto load_libraries = [&](const nlohmann::json& json_section,
                              auto& library_map,
                              const std::string& extension,
                              bool is_conversion) {
        for (auto it = json_section.begin(); it != json_section.end(); ++it) {
            std::string key = it.key();
            auto func_names = it.value();

            library_map[key] =
                std::make_unique<DynamicLibraryLoader>(key + extension);

            for (auto&& func_name : func_names) {
                auto func_name_str = func_name.get<std::string>();
                auto node_ui_name =
                    library_map[key]->template getFunction<const char*()>(
                        "node_ui_name_" + func_name_str);

                auto node_id_name =
                    library_map[key]->template getFunction<std::string()>(
                        "node_id_name_" + func_name_str);

                auto node_always_requred =
                    library_map[key]->template getFunction<bool()>(
                        "node_required_" + func_name_str);

                auto node_always_dirty =
                    library_map[key]->template getFunction<bool()>(
                        "node_always_dirty_" + func_name_str);

                auto node_declare =
                    library_map[key]
                        ->template getFunction<void(NodeDeclarationBuilder&)>(
                            "node_declare_" + func_name_str);

                if (!node_declare) {
                    spdlog::warn(
                        "Failed to load node_declare function for {}, maybe "
                        "because it is based on GPU or USD related",
                        func_name_str);
                    continue;
                }
                auto node_execution =
                    library_map[key]->template getFunction<bool(ExeParams)>(
                        "node_execution_" + func_name_str);

                NodeTypeInfo new_node;

                if (is_conversion) {
                    new_node.id_name =
                        node_id_name();  // For a conversion node, id name must
                                         // exist.
                    new_node.ui_name = "invisible";
                    new_node.INVISIBLE = true;
                    descriptor->register_conversion_name(node_id_name());
                }
                else {
                    new_node.id_name =
                        node_id_name ? node_id_name() : func_name_str;
                    new_node.ui_name =
                        node_ui_name ? node_ui_name() : new_node.id_name;
                }

                new_node.ALWAYS_REQUIRED =
                    node_always_requred ? node_always_requred() : false;

                new_node.ALWAYS_DIRTY =
                    node_always_dirty ? node_always_dirty() : false;
                if (new_node.ALWAYS_DIRTY) {
                    spdlog::info("{} is always dirty.", func_name_str.c_str());
                }

                const auto parallel_safe =
                    library_map[key]->template getFunction<bool()>(
                        "node_parallel_safe_" + func_name_str);
                new_node.PARALLEL_SAFE = parallel_safe && parallel_safe();

                new_node.set_declare_function(node_declare);
                auto trace = library_map[key]->template getFunction<void(ScalarProgram&)>(
                    "node_differentiable_" + func_name_str);
                if (trace && node_execution)
                    new_node.set_execution_function(
                        DifferentiableExecution{ node_execution, trace });
                else
                    new_node.set_execution_function(node_execution);

                descriptor->register_node(new_node);
            }
        }
    };

#ifdef _WIN32
    std::string extension = ".dll";
#else
    std::string extension = ".so";
#endif

    load_libraries(j["nodes"], node_libraries, extension, false);
    load_libraries(j["conversions"], conversion_libraries, extension, true);

    if (j.contains("palette")) {
        auto& palette = static_cast<DynamicDescriptor&>(*descriptor).palette;
        for (const auto& entry : j["palette"]) {
            palette.emplace(
                entry.at("id").get<std::string>(),
                NodePresentation{ entry.at("category"), entry.at("label"),
                                  entry.at("summary"), entry.value("detail", ""),
                                  entry.value("hidden", false), palette.size() });
        }
    }

    // Only scan for definitions after the native types for this domain exist.
    auto system = config_file_path.stem().string();
    if (system.ends_with("_nodes"))
        system.resize(system.size() - 6);
    auto scan = [&](const std::filesystem::path& directory) {
        try {
            rda::discover(descriptor, directory.string(), system);
        }
        catch (const std::exception& e) {
            spdlog::error("Loading RDA library {}: {}", directory.string(), e.what());
        }
    };
    scan(abs_path.parent_path() / "rda");
    if (const auto* library = std::getenv("RZ_RDA_PATH"); library && *library)
        scan(library);

    return true;
}

RUZINO_NAMESPACE_CLOSE_SCOPE
