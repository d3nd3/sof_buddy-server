#pragma once

// Runtime mod manifest (mods/<id>/mod.yaml).
//
// The parser intentionally implements a small, predictable YAML subset:
// top-level scalars, inline or block string lists, and lists of small mappings
// (permissions, requirements, cvars). That keeps the runtime free of a YAML
// library while still being pleasant for humans and AI authors.

#include <string>
#include <vector>

namespace mods {

struct ModCvarDecl {
    std::string key;
    std::string default_value;
    int flags = 1;  // engine CVAR_ARCHIVE
};

struct ModManifest {
    std::string id;
    std::string name;
    std::string version;
    std::string description;
    std::string entry = "mod.wasm";
    int api = 0;
    int memory_mb = 8;
    bool enabled = true;
    bool permissions_declared = false;
    std::vector<std::string> permissions;
    std::vector<std::string> requires;
    std::vector<std::string> conflicts;
    std::vector<ModCvarDecl> cvars;
};

// Parse and validate a manifest file. On failure, err explains the problem.
bool LoadManifestFile(const std::string& path, ModManifest& out, std::string& err);

// Parse and validate manifest text (used by tests/tools).
bool ParseManifest(const std::string& text, ModManifest& out, std::string& err);

bool IsValidModId(const std::string& id);
bool IsValidVersion(const std::string& version);

struct Dependency {
    std::string id;
    std::string op;       // empty, ">=", ">", "<=", "<", "=="
    std::string version;
};

// Parse "id" or "id>=1.2.3" style dependency syntax.
bool ParseDependency(const std::string& text, Dependency& out, std::string& err);
bool DependencySatisfied(const Dependency& dep, const std::string& have_version);
int CompareVersions(const std::string& a, const std::string& b);

}  // namespace mods
