#include <iiJson/Document.h>
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Text/Utf8.h>
#include <FileOperations.h>
#include <string>
#include <vector>
#include <set>
#include <cstdint>
#include "RootPath.h"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "HostPolicy.h"


#include <algorithm>
#include <limits>

namespace iiWebServer {
namespace {
// These helpers only inspect caller-owned JSON values and allocate local data.
// They never open the supplied paths or assume that a path identifies a disk.
bool text(const ii::json::Item &value, bool allowEmpty = false, int maximum = 512)
{
    if (!value.is_text()) return false;
    const auto string = value.text();
    return (allowEmpty || !string.empty()) && ii::core::utf16_units(string) <= maximum
        && ii::core::valid_utf8(string) && !string.contains('\0');
}

bool identifier(const ii::json::Item &value)
{
    if (!text(value, false, 128)) return false;
    const auto id = value.text();
    if (id == "." || id == "..") return false;
    for (const auto c : id) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) return false;
    }
    return true;
}

bool identity(const ii::json::Item &value)
{
    if (!value.is_object()) return false;
    const auto object = value.object();
    return object.field("authenticated").is_boolean() && object.field("authenticated").flag()
        && text(object.field("userId")) && text(object.field("deviceId"))
        && text(object.field("agentId"), true);
}

bool sameIdentity(const ii::json::Object &left, const ii::json::Object &right)
{
    return left.field("userId") == right.field("userId")
        && left.field("deviceId") == right.field("deviceId")
        && left.field("agentId") == right.field("agentId");
}

bool permissions(const ii::json::Item &value)
{
    if (!value.is_array() || value.array().empty()) return false;
    std::set<std::string> seen;
    for (const auto item : value.array()) {
        if (!item.is_text()) return false;
        const auto permission = item.text();
        if (permission != "list" && permission != "read" && permission != "write"
            && permission != "monitor") return false;
        if (seen.contains(permission)) return false;
        seen.insert(permission);
    }
    return true;
}

bool count(const ii::json::Item &value, std::uint64_t &result)
{
    if (!value.is_text()) return false;
    const auto number = value.text();
    if (number.empty() || number.size() > 20 || (number.size() > 1 && number[0] == '0')) return false;
    for (const auto c : number) if (c < '0' || c > '9') return false;
    const auto parsed = ii::core::parse_integer<std::uint64_t>(number);
    if (!parsed) return false;
    result = *parsed;
    return true;
}

bool status(const ii::json::Item &value)
{
    if (!value.is_object()) return false;
    const auto object = value.object();
    std::uint64_t total = 0, available = 0;
    const auto health = object.field("health").text();
    return object.size() == 4 && object.field("connected").is_boolean()
        && count(object.field("totalBytes"), total) && count(object.field("availableBytes"), available)
        && available <= total && (health == "healthy" || health == "warning"
                                  || health == "failed" || health == "unknown");
}

bool volume(const ii::json::Item &value)
{
    if (!value.is_object()) return false;
    const auto object = value.object();
    const auto root = object.field("root").text();
    const auto kind = object.field("kind").text();
    if (!identifier(object.field("id")) || !text(object.field("name"))
        || !text(object.field("root"), false, 4096) || !detail::absoluteRoot(root)
        || (kind != "directory" && kind != "disk")
        || !text(object.field("diskId"), kind == "directory")
        || (kind == "directory" && !object.field("diskId").text().empty())) return false;
    return !object.contains("status") || status(object.field("status"));
}

bool rootsOverlap(const std::string &left, const std::string &right)
{
    const auto nested = [](const std::string& parent, const std::string& child) {
        const auto prefix = parent.ends_with('/') ? parent : parent + '/';
#ifdef _WIN32
        const auto leftNative = iiFileProvider::fsio::path(parent).wstring();
        const auto rightNative = iiFileProvider::fsio::path(child).wstring();
        const auto count = int(leftNative.size());
        if (rightNative.size() < leftNative.size() ||
            CompareStringOrdinal(leftNative.data(),count,rightNative.data(),count,TRUE) != CSTR_EQUAL) return false;
        return rightNative.size()==leftNative.size() || parent.ends_with('/') || rightNative[leftNative.size()] == L'/';
#else
        return child == parent || child.starts_with(prefix);
#endif
    };
    return nested(left, right) || nested(right, left);
}

bool validState(const ii::json::Object &state)
{
    if (state.field("schema").int32() != 1 || !state.field("schema").is_number()
        || !state.field("volumes").is_array() || !state.field("grants").is_array()) return false;
    const auto volumes = state.field("volumes").array();
    const auto grants = state.field("grants").array();
    std::set<std::string> ids, disks;
    std::vector<std::string> roots;
    for (const auto item : volumes) {
        if (!volume(item)) return false;
        const auto object = item.object();
        const auto id = object.field("id").text();
        const auto root = object.field("root").text();
        const auto disk = object.field("diskId").text();
        if (ids.contains(id) || (!disk.empty() && disks.contains(disk))) return false;
        for (const auto &other : roots) if (rootsOverlap(root, other)) return false;
        ids.insert(id); roots.push_back(root); if (!disk.empty()) disks.insert(disk);
    }
    for (std::ptrdiff_t i = 0; i < grants.size(); ++i) {
        if (!grants[i].is_object()) return false;
        const auto grant = grants[i].object();
        if (!ids.contains(grant.field("volumeId").text())
            || !identity(grant.field("identity")) || !permissions(grant.field("permissions"))) return false;
        for (std::ptrdiff_t j = 0; j < i; ++j) {
            const auto prior = grants[j].object();
            if (prior.field("volumeId") == grant.field("volumeId")
                && sameIdentity(prior.field("identity").object(), grant.field("identity").object())) return false;
        }
    }
    return true;
}

ii::json::Object error(const std::string &code) { return {{"ok", false}, {"error", code}}; }

bool allowed(const ii::json::Array &grants, const std::string &id, const ii::json::Object &who,
             const std::string &permission)
{
    for (const auto value : grants) {
        const auto grant = value.object();
        if (grant.field("volumeId").text() == id
            && sameIdentity(grant.field("identity").object(), who)
            && std::ranges::contains(grant.field("permissions").array(), ii::json::Item(permission))) return true;
    }
    return false;
}

int volumeIndex(const ii::json::Array &volumes, const std::string &id)
{
    for (std::ptrdiff_t i = 0; i < volumes.size(); ++i)
        if (volumes[i].object().field("id").text() == id) return int(i);
    return -1;
}
} // namespace

HostPolicyResult HostPolicy::execute(const ii::json::Object &input, const ii::json::Object &request,
                                     HostPolicyAuthority authority) const
{
    ii::json::Object state = input.empty() ? ii::json::Object{{"schema", 1}, {"volumes", ii::json::Array{}},
                                                      {"grants", ii::json::Array{}}} : input;
    const auto fail = [&input](const std::string &code) { return HostPolicyResult{input, error(code)}; };
    if (!validState(state)) return fail("invalid_state");
    auto volumes = state.field("volumes").array();
    auto grants = state.field("grants").array();
    const auto op = request.field("op").text();
    const bool management = op == "register" || op == "unregister" || op == "grant" || op == "revoke";
    const bool observing = op == "observe";
    const bool access = op == "list" || op == "authorize" || op == "status";
    if ((management && authority != HostPolicyAuthority::Control)
        || (observing && authority != HostPolicyAuthority::Observation)
        || (access && authority != HostPolicyAuthority::Request)) return fail("access_denied");
    const auto id = request.field("volumeId").text();

    if (op == "register") {
        const auto value = request.field("volume");
        if (!volume(value) || value.object().contains("status")) return fail("invalid_volume");
        volumes.push_back(value); state.set("volumes", volumes);
        if (!validState(state)) return fail("conflicting_volume");
    } else if (op == "unregister") {
        const auto index = volumeIndex(volumes, id);
        if (index < 0) return fail("unknown_volume");
        volumes.erase(volumes.begin()+index);
        ii::json::Array retained;
        for (const auto value : grants) if (value.object().field("volumeId").text() != id) retained.push_back(value);
        state.set("volumes", volumes); state.set("grants", retained);
    } else if (op == "grant" || op == "revoke") {
        if (volumeIndex(volumes, id) < 0 || !identity(request.field("identity"))) return fail("invalid_grant");
        if (op == "grant" && !permissions(request.field("permissions"))) return fail("invalid_grant");
        const auto who = request.field("identity").object();
        ii::json::Array retained;
        for (const auto value : grants) {
            const auto grant = value.object();
            if (grant.field("volumeId").text() != id
                || !sameIdentity(grant.field("identity").object(), who)) retained.push_back(value);
        }
        if (op == "grant") retained.push_back(ii::json::Object{{"volumeId", id}, {"identity", who},
                                                        {"permissions", request.field("permissions")}});
        state.set("grants", retained);
    } else if (op == "observe") {
        const auto index = volumeIndex(volumes, id);
        if (index < 0 || !status(request.field("status"))) return fail("invalid_observation");
        auto item = volumes[index].object(); item.set("status", request.field("status"));
        volumes[index] = item; state.set("volumes", volumes);
    } else if (op == "list" || op == "authorize" || op == "status") {
        if (!identity(request.field("identity"))) return fail("access_denied");
        const auto who = request.field("identity").object();
        if (op == "list") {
            ii::json::Array visible;
            for (const auto value : volumes) {
                const auto item = value.object(); const auto volumeId = item.field("id").text();
                if (allowed(grants, volumeId, who, "list") || allowed(grants, volumeId, who, "read")
                    || allowed(grants, volumeId, who, "write") || allowed(grants, volumeId, who, "monitor"))
                    visible.push_back(ii::json::Object{{"id", volumeId}, {"name", item.field("name")}, {"kind", item.field("kind")}});
            }
            return {state, {{"ok", true}, {"volumes", visible}}};
        }
        const auto index = volumeIndex(volumes, id);
        if (index < 0) return fail("access_denied");
        if (op == "status") {
            if (!allowed(grants, id, who, "monitor")) return fail("access_denied");
            const auto item = volumes[index].object();
            if (!item.contains("status")) return fail("status_unavailable");
            return {state, {{"ok", true}, {"status", item.field("status")}}};
        }
        const auto fileOp = request.field("fileOperation").text();
        std::string permission;
        if (fileOp == "list") permission = "list";
        else if (fileOp == "stat" || fileOp == "read") permission = "read";
        else if (fileOp == "write" || fileOp == "mkdir") permission = "write";
        if (permission.empty() || !allowed(grants, id, who, permission)) return fail("access_denied");
        return {state, {{"ok", true}, {"volumeId", id}}};
    } else {
        return fail("unsupported_operation");
    }
    return {state, {{"ok", true}}};
}
} // namespace iiWebServer
