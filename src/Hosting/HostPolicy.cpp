#include "HostPolicy.h"

#include <QDir>
#include <QJsonArray>
#include <QSet>
#include <QStringList>

#include <algorithm>
#include <limits>

namespace iiWebServer {
namespace {
// These helpers only inspect caller-owned JSON values and allocate local data.
// They never open the supplied paths or assume that a path identifies a disk.
bool text(const QJsonValue &value, bool allowEmpty = false, int maximum = 512)
{
    if (!value.isString()) return false;
    const auto string = value.toString();
    return (allowEmpty || !string.isEmpty()) && string.size() <= maximum
        && string.isValidUtf16() && !string.contains(QChar::Null);
}

bool identifier(const QJsonValue &value)
{
    if (!text(value, false, 128)) return false;
    const auto id = value.toString();
    if (id == "." || id == "..") return false;
    for (const auto c : id) {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.')) return false;
    }
    return true;
}

bool identity(const QJsonValue &value)
{
    if (!value.isObject()) return false;
    const auto object = value.toObject();
    return object.value("authenticated").isBool() && object.value("authenticated").toBool()
        && text(object.value("userId")) && text(object.value("deviceId"))
        && text(object.value("agentId"), true);
}

bool sameIdentity(const QJsonObject &left, const QJsonObject &right)
{
    return left.value("userId") == right.value("userId")
        && left.value("deviceId") == right.value("deviceId")
        && left.value("agentId") == right.value("agentId");
}

bool permissions(const QJsonValue &value)
{
    if (!value.isArray() || value.toArray().isEmpty()) return false;
    QSet<QString> seen;
    for (const auto item : value.toArray()) {
        if (!item.isString()) return false;
        const auto permission = item.toString();
        if (permission != "list" && permission != "read" && permission != "write"
            && permission != "monitor") return false;
        if (seen.contains(permission)) return false;
        seen.insert(permission);
    }
    return true;
}

bool count(const QJsonValue &value, quint64 &result)
{
    if (!value.isString()) return false;
    const auto number = value.toString();
    if (number.isEmpty() || number.size() > 20 || (number.size() > 1 && number[0] == '0')) return false;
    for (const auto c : number) if (c < '0' || c > '9') return false;
    bool valid = false;
    result = number.toULongLong(&valid);
    return valid;
}

bool status(const QJsonValue &value)
{
    if (!value.isObject()) return false;
    const auto object = value.toObject();
    quint64 total = 0, available = 0;
    const auto health = object.value("health").toString();
    return object.size() == 4 && object.value("connected").isBool()
        && count(object.value("totalBytes"), total) && count(object.value("availableBytes"), available)
        && available <= total && (health == "healthy" || health == "warning"
                                  || health == "failed" || health == "unknown");
}

bool volume(const QJsonValue &value)
{
    if (!value.isObject()) return false;
    const auto object = value.toObject();
    const auto root = object.value("root").toString();
    const auto kind = object.value("kind").toString();
    if (!identifier(object.value("id")) || !text(object.value("name"))
        || !text(object.value("root"), false, 4096) || !QDir::isAbsolutePath(root)
        || QDir::cleanPath(root) != root || root.contains('\\')
        || (kind != "directory" && kind != "disk")
        || !text(object.value("diskId"), kind == "directory")
        || (kind == "directory" && !object.value("diskId").toString().isEmpty())) return false;
    return !object.contains("status") || status(object.value("status"));
}

bool rootsOverlap(const QString &left, const QString &right)
{
#ifdef Q_OS_WIN
    constexpr auto sensitivity = Qt::CaseInsensitive;
#else
    constexpr auto sensitivity = Qt::CaseSensitive;
#endif
    const auto nested = [sensitivity](const QString &parent, const QString &child) {
        const auto prefix = parent.endsWith('/') ? parent : parent + '/';
        return child.compare(parent, sensitivity) == 0 || child.startsWith(prefix, sensitivity);
    };
    return nested(left, right) || nested(right, left);
}

bool validState(const QJsonObject &state)
{
    if (state.value("schema").toInt() != 1 || !state.value("schema").isDouble()
        || !state.value("volumes").isArray() || !state.value("grants").isArray()) return false;
    const auto volumes = state.value("volumes").toArray();
    const auto grants = state.value("grants").toArray();
    QSet<QString> ids, disks;
    QStringList roots;
    for (const auto item : volumes) {
        if (!volume(item)) return false;
        const auto object = item.toObject();
        const auto id = object.value("id").toString();
        const auto root = object.value("root").toString();
        const auto disk = object.value("diskId").toString();
        if (ids.contains(id) || (!disk.isEmpty() && disks.contains(disk))) return false;
        for (const auto &other : roots) if (rootsOverlap(root, other)) return false;
        ids.insert(id); roots.append(root); if (!disk.isEmpty()) disks.insert(disk);
    }
    for (qsizetype i = 0; i < grants.size(); ++i) {
        if (!grants[i].isObject()) return false;
        const auto grant = grants[i].toObject();
        if (!ids.contains(grant.value("volumeId").toString())
            || !identity(grant.value("identity")) || !permissions(grant.value("permissions"))) return false;
        for (qsizetype j = 0; j < i; ++j) {
            const auto prior = grants[j].toObject();
            if (prior.value("volumeId") == grant.value("volumeId")
                && sameIdentity(prior.value("identity").toObject(), grant.value("identity").toObject())) return false;
        }
    }
    return true;
}

QJsonObject error(const QString &code) { return {{"ok", false}, {"error", code}}; }

bool allowed(const QJsonArray &grants, const QString &id, const QJsonObject &who,
             const QString &permission)
{
    for (const auto value : grants) {
        const auto grant = value.toObject();
        if (grant.value("volumeId").toString() == id
            && sameIdentity(grant.value("identity").toObject(), who)
            && grant.value("permissions").toArray().contains(permission)) return true;
    }
    return false;
}

int volumeIndex(const QJsonArray &volumes, const QString &id)
{
    for (qsizetype i = 0; i < volumes.size(); ++i)
        if (volumes[i].toObject().value("id").toString() == id) return int(i);
    return -1;
}
} // namespace

HostPolicyResult HostPolicy::execute(const QJsonObject &input, const QJsonObject &request,
                                     HostPolicyAuthority authority) const
{
    QJsonObject state = input.isEmpty() ? QJsonObject{{"schema", 1}, {"volumes", QJsonArray{}},
                                                      {"grants", QJsonArray{}}} : input;
    const auto fail = [&input](const QString &code) { return HostPolicyResult{input, error(code)}; };
    if (!validState(state)) return fail("invalid_state");
    auto volumes = state.value("volumes").toArray();
    auto grants = state.value("grants").toArray();
    const auto op = request.value("op").toString();
    const bool management = op == "register" || op == "unregister" || op == "grant" || op == "revoke";
    const bool observing = op == "observe";
    const bool access = op == "list" || op == "authorize" || op == "status";
    if ((management && authority != HostPolicyAuthority::Control)
        || (observing && authority != HostPolicyAuthority::Observation)
        || (access && authority != HostPolicyAuthority::Request)) return fail("access_denied");
    const auto id = request.value("volumeId").toString();

    if (op == "register") {
        const auto value = request.value("volume");
        if (!volume(value) || value.toObject().contains("status")) return fail("invalid_volume");
        volumes.append(value); state.insert("volumes", volumes);
        if (!validState(state)) return fail("conflicting_volume");
    } else if (op == "unregister") {
        const auto index = volumeIndex(volumes, id);
        if (index < 0) return fail("unknown_volume");
        volumes.removeAt(index);
        QJsonArray retained;
        for (const auto value : grants) if (value.toObject().value("volumeId").toString() != id) retained.append(value);
        state.insert("volumes", volumes); state.insert("grants", retained);
    } else if (op == "grant" || op == "revoke") {
        if (volumeIndex(volumes, id) < 0 || !identity(request.value("identity"))) return fail("invalid_grant");
        if (op == "grant" && !permissions(request.value("permissions"))) return fail("invalid_grant");
        const auto who = request.value("identity").toObject();
        QJsonArray retained;
        for (const auto value : grants) {
            const auto grant = value.toObject();
            if (grant.value("volumeId").toString() != id
                || !sameIdentity(grant.value("identity").toObject(), who)) retained.append(value);
        }
        if (op == "grant") retained.append(QJsonObject{{"volumeId", id}, {"identity", who},
                                                        {"permissions", request.value("permissions")}});
        state.insert("grants", retained);
    } else if (op == "observe") {
        const auto index = volumeIndex(volumes, id);
        if (index < 0 || !status(request.value("status"))) return fail("invalid_observation");
        auto item = volumes[index].toObject(); item.insert("status", request.value("status"));
        volumes[index] = item; state.insert("volumes", volumes);
    } else if (op == "list" || op == "authorize" || op == "status") {
        if (!identity(request.value("identity"))) return fail("access_denied");
        const auto who = request.value("identity").toObject();
        if (op == "list") {
            QJsonArray visible;
            for (const auto value : volumes) {
                const auto item = value.toObject(); const auto volumeId = item.value("id").toString();
                if (allowed(grants, volumeId, who, "list") || allowed(grants, volumeId, who, "read")
                    || allowed(grants, volumeId, who, "write") || allowed(grants, volumeId, who, "monitor"))
                    visible.append(QJsonObject{{"id", volumeId}, {"name", item.value("name")}, {"kind", item.value("kind")}});
            }
            return {state, {{"ok", true}, {"volumes", visible}}};
        }
        const auto index = volumeIndex(volumes, id);
        if (index < 0) return fail("access_denied");
        if (op == "status") {
            if (!allowed(grants, id, who, "monitor")) return fail("access_denied");
            const auto item = volumes[index].toObject();
            if (!item.contains("status")) return fail("status_unavailable");
            return {state, {{"ok", true}, {"status", item.value("status")}}};
        }
        const auto fileOp = request.value("fileOperation").toString();
        QString permission;
        if (fileOp == "list") permission = "list";
        else if (fileOp == "stat" || fileOp == "read") permission = "read";
        else if (fileOp == "write" || fileOp == "mkdir") permission = "write";
        if (permission.isEmpty() || !allowed(grants, id, who, permission)) return fail("access_denied");
        return {state, {{"ok", true}, {"volumeId", id}}};
    } else {
        return fail("unsupported_operation");
    }
    return {state, {{"ok", true}}};
}
} // namespace iiWebServer
