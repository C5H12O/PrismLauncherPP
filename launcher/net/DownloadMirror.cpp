// SPDX-License-Identifier: GPL-3.0-only
/*
 *  Prism Launcher - Minecraft Launcher
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, version 3.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "DownloadMirror.h"

namespace {
const QString s_bmclapiHost = QStringLiteral("bmclapi2.bangbang93.com");
const QString s_mcimHost = QStringLiteral("mod.mcimirror.top");

// Returns the mirrored path for a known host, or a null QString if the host is not mirrored.
QString mirroredPath(const QString& host, const QString& path)
{
    // 原版（Mojang）资源保持官方源：launcher meta / piston / libraries / assets 一律不镜像

    // 只镜像 Forge/Fabric/NeoForge/Quilt 的 maven 仓库
    if (host == "maven.minecraftforge.net" || host == "maven.fabricmc.net") {
        return "/maven" + path;
    }

    if (host == "files.minecraftforge.net") {
        return path.startsWith("/maven") ? path : QString();
    }

    if (host == "maven.neoforged.net") {
        if (!path.startsWith("/releases/"))
            return QString();
        return "/maven" + path.mid(static_cast<int>(sizeof("/releases") - 1));
    }

    if (host == "maven.quiltmc.org") {
        if (!path.startsWith("/repository/release/"))
            return QString();
        return "/maven" + path.mid(static_cast<int>(sizeof("/repository/release") - 1));
    }

    if (host == "meta.fabricmc.net") {
        return "/fabric-meta" + path;
    }

    if (host == "meta.quiltmc.org") {
        return "/quilt-meta" + path;
    }

    return QString();
}
}  // namespace

QUrl Net::Mirror::toMcimApi(const QUrl& url)
{
    if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https"))
        return url;

    const QString host = url.host().toLower();
    QString path;

    // MCIM 的 API 镜像路径规则：/modrinth/v2/... 与 /curseforge/v1/...
    // 注意：文件 CDN（cdn.modrinth.com / edge.forgecdn.net）实测只是 302 回官方 CDN，
    // 镜像它们只会平白多一跳，因此这里不做替换。
    if (host == "api.modrinth.com" || host == "staging-api.modrinth.com") {
        path = "/modrinth" + url.path();
    } else if (host == "api.curseforge.com") {
        path = "/curseforge" + url.path();
    } else {
        return url;
    }

    QUrl mirrored = url;
    mirrored.setHost(s_mcimHost);
    mirrored.setPort(-1);
    mirrored.setPath(path);
    return mirrored;
}

QUrl Net::Mirror::toBmclapi(const QUrl& url)
{
    if (!url.isValid() || (url.scheme() != "http" && url.scheme() != "https"))
        return url;

    const QString path = mirroredPath(url.host().toLower(), url.path());
    if (path.isNull())
        return url;

    QUrl mirrored = url;
    mirrored.setHost(s_bmclapiHost);
    mirrored.setPort(-1);
    mirrored.setPath(path);
    return mirrored;
}
