// SPDX-License-Identifier: GPL-3.0-only
/*
 *  Prism Launcher - Minecraft Launcher
 *  Copyright (c) 2022 flowln <flowlnlnln@gmail.com>
 *  Copyright (C) 2022 Sefa Eyeoglu <contact@scrumplex.net>
 *  Copyright (C) 2023 TheKodeToad <TheKodeToad@proton.me>
 *  Copyright (C) 2023 Rachel Powers <508861+Ryex@users.noreply.github.com>
 *  Copyright (c) 2023 Trial97 <alexandru.tripon97@gmail.com>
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
 *
 * This file incorporates work covered by the following copyright and
 * permission notice:
 *
 *      Copyright 2013-2021 MultiMC Contributors
 *
 *      Licensed under the Apache License, Version 2.0 (the "License");
 *      you may not use this file except in compliance with the License.
 *      You may obtain a copy of the License at
 *
 *          http://www.apache.org/licenses/LICENSE-2.0
 *
 *      Unless required by applicable law or agreed to in writing, software
 *      distributed under the License is distributed on an "AS IS" BASIS,
 *      WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *      See the License for the specific language governing permissions and
 *      limitations under the License.
 */

#include "Request.h"

#include <QDateTime>
#include <QFileInfo>
#include <QHash>
#include <QHttpMultiPart>
#include <QIODevice>
#include <QLocale>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QSet>
#include <QUrl>
#include <algorithm>
#include <cstdint>
#include <memory>
#include <utility>
#include <variant>

#ifdef LAUNCHER_APPLICATION
#include "Application.h"
#include "net/ApiHeaderProxy.h"
#include "net/ChecksumValidator.h"
#include "net/DownloadMirror.h"
#include "net/MetaCacheSink.h"
#include "settings/SettingsObject.h"
#else
#include "BuildConfig.h"
#endif
#include "net/ByteArraySink.h"
#include "net/FileSink.h"
#include "net/Logging.h"
#include "tasks/Task.h"

#include "MMCTime.h"
#include "StringUtils.h"

namespace Net {

namespace {
auto logCatForMethod(HttpMethod method) -> Request::LogCatFunc
{
    switch (method.value()) {
        case HttpMethod::Get:
            return taskDownloadLogC;
        case HttpMethod::Post:
            return taskUploadLogC;
        default:
            break;
    }
    return taskNetLogC;
}

// 模组 CDN：这些主机支持 Range，适合单文件多连接下载
bool isModCdnHost(const QString& host)
{
    return host == "cdn.modrinth.com" || host == "cdn-raw.modrinth.com" || host == "edge.forgecdn.net" ||
           host == "mediafilez.forgecdn.net" || host == "media.forgecdn.net";
}

constexpr qint64 kMinSegmentedSize = 512 * 1024;   // 小于 512 KiB 的文件没必要分段
constexpr qint64 kMinSegmentSize = 128 * 1024;     // 每段至少 128 KiB
constexpr int kMaxSegments = 16;
constexpr int kMaxSegmentRetries = 10;             // 单个分段的最大重试次数

// 分段下载的每连接超时：至少要给 60 秒空闲容忍，否则慢速网络下排队的分段会被判超时
int segmentTransferTimeoutMs()
{
#ifdef LAUNCHER_APPLICATION
    const int seconds = APPLICATION->settings()->get("RequestTimeout").toInt();
    if (seconds <= 0) {
        return 0;  // 0 表示不限制
    }
    return std::max(seconds, 60) * 1000;
#else
    return 0;
#endif
}

// ---- 模组 API 镜像（MCIM）健康状态 ----
// 镜像不可用时，避免每个请求都先撞一次镜像；失败到一定次数后短暂熔断，回到官方源。
#ifdef LAUNCHER_APPLICATION
QSet<QString> s_mcimMissingUrls;            // 镜像明确返回 404/403 的官方 URL
QHash<QString, int> s_mcimHostFailures;     // 官方主机 -> 连续失败次数
QHash<QString, qint64> s_mcimHostDownUntil; // 官方主机 -> 熔断解除时间（毫秒时间戳）

constexpr int kMcimFailuresBeforeCooldown = 3;
constexpr qint64 kMcimCooldownMs = 5 * 60 * 1000;

bool mcimHostUsable(const QString& host)
{
    return s_mcimHostDownUntil.value(host, 0) <= QDateTime::currentMSecsSinceEpoch();
}

void noteMcimFailure(const QUrl& officialUrl, int status)
{
    // 404/403 说明镜像没有这个资源，只记住这一条 URL，不影响同主机的其他请求
    if (status == 404 || status == 403) {
        s_mcimMissingUrls.insert(officialUrl.toString());
        return;
    }

    const auto host = officialUrl.host().toLower();
    const int failures = s_mcimHostFailures.value(host) + 1;
    if (failures >= kMcimFailuresBeforeCooldown) {
        s_mcimHostFailures[host] = 0;
        s_mcimHostDownUntil[host] = QDateTime::currentMSecsSinceEpoch() + kMcimCooldownMs;
    } else {
        s_mcimHostFailures[host] = failures;
    }
}

void noteMcimSuccess(const QUrl& officialUrl)
{
    const auto host = officialUrl.host().toLower();
    s_mcimHostFailures.remove(host);
    s_mcimHostDownUntil.remove(host);
}
#endif
}  // namespace

Request::Request() : Request(Spec{}) {}

Request::Request(const QUrl& url, Options options, const QString& name)
    : Request(Spec{ .method = HttpMethod::Get, .url = url, .data = std::monostate{}, .options = options, .name = name })
{}

Request::Request(const QUrl& url, QByteArray postData, Options options)
    : Request(Spec{ .method = HttpMethod::Post, .url = url, .data = std::move(postData), .options = options })
{}

Request::Request(const Spec& spec) : m_options(spec.options), m_url(spec.url), m_httpMethod(spec.method), m_postData(spec.data)
{
    connect(&m_retryTimer, &QTimer::timeout, this, &Request::executeTask);

    if (spec.name.isEmpty()) {
        setObjectName(QString("BYTES:") + m_url.toString());
    } else {
        setObjectName(spec.name);
    }
    m_logCat = logCatForMethod(m_httpMethod);
#ifdef LAUNCHER_APPLICATION
    if (spec.options.testFlag(Option::AddAPIHeaders)) {
        addHeaderProxy(std::make_unique<ApiHeaderProxy>());
    }
#endif
}

void Request::addValidator(Validator* v)
{
    m_sink->addValidator(v);
}

void Request::executeTask()
{
#ifdef LAUNCHER_APPLICATION
    const auto downloadSource = APPLICATION->settings()->get("DownloadSource").toString();
    if (downloadSource == "bmclapi") {
        m_url = Net::Mirror::toBmclapi(m_url);
    }

    // 模组 API（Modrinth / CurseForge）优先走 MCIM 镜像，失败时自动回退官方源
    if (!m_mirrorDecided) {
        m_mirrorDecided = true;
        m_officialUrl = m_url;
        const bool mirrorEnabled = APPLICATION->settings()->get("ModMirror").toBool();
        if (mirrorEnabled && !s_mcimMissingUrls.contains(m_officialUrl.toString()) &&
            mcimHostUsable(m_officialUrl.host().toLower())) {
            const auto mirrored = Net::Mirror::toMcimApi(m_officialUrl);
            if (mirrored != m_officialUrl) {
                m_url = mirrored;
                m_usingMcim = true;
            }
        }
    }
#endif

    setStatus(tr("Requesting %1").arg(StringUtils::truncateUrlHumanFriendly(m_url, 80)));

    if (m_network == nullptr) {
#ifdef LAUNCHER_APPLICATION
        m_network = APPLICATION->network();
#else
        qCCritical(m_logCat) << getUid().toString() << "No network manager set for request:" << m_url.toString();
        emitFailed("No network manager set for request");
        return;
#endif
    }
    if (getState() == Task::State::AbortedByUser) {
        qCWarning(m_logCat) << getUid().toString() << "Attempt to start an aborted Request:" << m_url.toString();
        emitAborted();
        return;
    }

    QNetworkRequest request(m_url);
    auto result = m_sink->init(request);
    if (!result) {
        emitFailed(result.error());
        return;
    }
    switch (*result) {
        case Sink::InitType::Ok:
            qCDebug(m_logCat) << getUid().toString() << "Running" << m_url.toString();
            break;
        case Sink::InitType::CacheHit:
            qCDebug(m_logCat) << getUid().toString() << "Request cache hit" << m_url.toString();
            emitSucceeded();
            return;
    }

#ifdef LAUNCHER_APPLICATION
    auto userAgent = APPLICATION->getUserAgent();
#else
    auto userAgent = BuildConfig.USER_AGENT;
#endif
    request.setHeader(QNetworkRequest::UserAgentHeader, userAgent.toUtf8());
    for (auto& headerProxy : m_headerProxies) {
        headerProxy->writeHeaders(request);
    }

#ifdef LAUNCHER_APPLICATION
    // RequestTimeout 单位为秒；0（或负数）表示不限制超时，即真正的无限等待
    const int timeoutSeconds = APPLICATION->settings()->get("RequestTimeout").toInt();
    request.setTransferTimeout(timeoutSeconds > 0 ? timeoutSeconds * 1000 : 0);
#else
    request.setTransferTimeout();
#endif

    m_lastProgressTime = std::chrono::steady_clock::now();
    m_lastProgressBytes = 0;

    // 模组 CDN 的单文件下载走多连接分段下载（服务器支持 Range 时）
    if (m_options.testFlag(Option::MultiThreaded) && isModCdnHost(m_url.host().toLower()) &&
        dynamic_cast<FileSink*>(m_sink.get()) != nullptr) {
        startSegmentedDownload(request);
        return;
    }

    auto* rep = getReply(request);
    if (rep == nullptr) {  // it failed
        return;
    }
    m_reply.reset(rep);
    connect(rep, &QNetworkReply::uploadProgress, this, &Request::onProgress);
    connect(rep, &QNetworkReply::downloadProgress, this, &Request::onProgress);
    connect(rep, &QNetworkReply::finished, this, &Request::downloadFinished);
    connect(rep, &QNetworkReply::errorOccurred, this, &Request::downloadError);
    connect(rep, &QNetworkReply::sslErrors, this, &Request::sslErrors);
    connect(rep, &QNetworkReply::readyRead, this, &Request::downloadReadyRead);
}

void Request::onProgress(qint64 bytesReceived, qint64 bytesTotal)
{
    auto now = std::chrono::steady_clock::now();
    auto elapsed = now - m_lastProgressTime;

    // use milliseconds for speed precision
    auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed);
    auto bytesReceivedSince = bytesReceived - m_lastProgressBytes;
    auto dlSpeedBps = static_cast<double>(bytesReceivedSince) / static_cast<double>(elapsedMs.count()) * 1000;
    auto remainingTimeS = static_cast<double>(bytesTotal - bytesReceived) / dlSpeedBps;

    //: Current amount of bytes downloaded, out of the total amount of bytes in the download
    QString dlProgress = tr("%1 / %2")
                             .arg(StringUtils::humanReadableFileSize(static_cast<double>(bytesReceived)))
                             .arg(StringUtils::humanReadableFileSize(static_cast<double>(bytesTotal)));

    QString dlSpeedStr;
    if (elapsedMs.count() > 0) {
        auto strEta = bytesTotal > 0 ? Time::humanReadableDuration(remainingTimeS) : tr("unknown");
        //: Download speed, in bytes per second (remaining download time in parenthesis)
        dlSpeedStr = tr("%1 /s (%2)").arg(StringUtils::humanReadableFileSize(dlSpeedBps)).arg(strEta);
    } else {
        //: Download speed at 0 bytes per second
        dlSpeedStr = tr("0 B/s");
    }

    setDetails(dlProgress + "\n" + dlSpeedStr);

    setProgress(bytesReceived, bytesTotal);
}

void Request::downloadError(QNetworkReply::NetworkError error)
{
    if (error == QNetworkReply::OperationCanceledError) {
        qCCritical(m_logCat) << getUid().toString() << "Aborted" << m_url.toString();
        m_state = State::Failed;
    } else if (replyStatusCode() == 429 /* HTTP Too Many Requests*/ && m_options.testFlag(Option::AutoRetry)) {
        qCDebug(m_logCat) << getUid().toString() << "Rate Limited!";
        auto delay = static_cast<int64_t>(10 * std::pow(2, m_retryCount));
        if (m_reply->hasRawHeader("Retry-After")) {
            auto retryAfter = m_reply->rawHeader("Retry-After");
            if (retryAfter.trimmed().endsWith("GMT")) /* HTTP Date format */ {
                auto afterTimestamp = QDateTime::fromString(QString::fromUtf8(retryAfter.trimmed()), "ddd, dd MMM yyyy HH:mm:ss 'GMT'");
                if (afterTimestamp.isValid()) {
                    auto seconds = QDateTime::currentDateTime().secsTo(afterTimestamp);
                    if (seconds > 0) {
                        delay = seconds;
                    }
                }
            } else {
                bool ok = false;
                auto seconds = retryAfter.toLongLong(&ok);
                if (ok && seconds > 0) {
                    delay = seconds;
                }
            }
        }
        handleAutoRetry(delay);
    } else {
        if (m_options.testFlag(Option::AcceptLocalFiles)) {
            if (m_sink->hasLocalData()) {
                m_state = State::Succeeded;
                return;
            }
        }
        // error happened during download.
        qCCritical(m_logCat) << getUid().toString() << "Failed" << m_url.toString() << "with error" << error;
        if (m_reply) {
            qCCritical(m_logCat) << getUid().toString() << "HTTP status:" << replyStatusCode() << errorString();
        }
        if (m_errorResponse.size() > 0) {
            qCCritical(m_logCat) << getUid().toString() << "Response from server:" << m_errorResponse;
        }
        m_state = State::Failed;
    }
}

bool Request::tryFallbackToOfficial()
{
#ifdef LAUNCHER_APPLICATION
    if (!m_usingMcim || m_mcimFallbackTried || getState() == Task::State::AbortedByUser) {
        return false;
    }

    m_mcimFallbackTried = true;
    m_usingMcim = false;
    noteMcimFailure(m_officialUrl, replyStatusCode());

    qCWarning(m_logCat) << getUid().toString() << "Mod mirror failed (HTTP" << replyStatusCode() << "), falling back to"
                        << m_officialUrl.toString();

    m_url = m_officialUrl;
    m_retryCount = 0;
    m_redirectCount = 0;
    m_errorResponse.clear();
    m_state = State::Running;

    if (m_reply) {
        // 当前可能就在这个 reply 的 finished 槽里，只能 disconnect + deleteLater，不能直接 delete
        auto* reply = m_reply.release();
        reply->disconnect(this);
        reply->deleteLater();
    }
    m_sink->abort();

    executeTask();
    return true;
#else
    return false;
#endif
}

Request::~Request()
{
    // 分段下载的回调都绑在 this 上，析构前先断开并释放 reply
    for (auto& segment : m_segments) {
        if (segment->reply != nullptr) {
            auto* reply = segment->reply;
            segment->reply = nullptr;
            reply->disconnect(this);
            reply->abort();
            reply->deleteLater();
        }
    }
}

void Request::sslErrors(const QList<QSslError>& errors)
{
    int i = 1;
    for (const auto& error : errors) {
        qCCritical(m_logCat).nospace() << getUid().toString() << " Request " << m_url.toString() << " SSL Error #" << i << ": "
                                       << error.errorString();
        auto cert = error.certificate();
        qCCritical(m_logCat) << getUid().toString() << "Certificate in question:\n" << cert.toText();
        i++;
    }

    // Accept the certificate chain no matter what it contains.
    if (m_reply) {
        m_reply->ignoreSslErrors(errors);
    }
}

auto Request::handleRedirect() -> bool
{
    QUrl redirect = m_reply->header(QNetworkRequest::LocationHeader).toUrl();
    if (!redirect.isValid()) {
        if (!m_reply->hasRawHeader("Location")) {
            // no redirect -> it's fine to continue
            return false;
        }
        // there is a Location header, but it's not correct. we need to apply some workarounds...
        QByteArray redirectBA = m_reply->rawHeader("Location");
        if (redirectBA.size() == 0) {
            // empty, yet present redirect header? WTF?
            return false;
        }
        QString redirectStr = QString::fromUtf8(redirectBA);

        if (redirectStr.startsWith("//")) {
            /*
             * IF the URL begins with //, we need to insert the URL scheme.
             * See: https://bugreports.qt.io/browse/QTBUG-41061
             * See: http://tools.ietf.org/html/rfc3986#section-4.2
             */
            redirectStr = m_reply->url().scheme() + ":" + redirectStr;
        } else if (redirectStr.startsWith("/")) {
            /*
             * IF the URL begins with /, we need to process it as a relative URL
             */
            auto url = m_reply->url();
            url.setPath(redirectStr, QUrl::TolerantMode);
            redirectStr = url.toString();
        }

        /*
         * Next, make sure the URL is parsed in tolerant mode. Qt doesn't parse the location header in tolerant mode, which causes
         * issues.
         * FIXME: report Qt bug for this
         */
        redirect = QUrl(redirectStr, QUrl::TolerantMode);
        if (!redirect.isValid()) {
            qCWarning(m_logCat) << getUid().toString() << "Failed to parse redirect URL:" << redirectStr;
            downloadError(QNetworkReply::ProtocolFailure);
            return false;
        }
        qCDebug(m_logCat) << getUid().toString() << "Fixed location header:" << redirect;
    } else {
        qCDebug(m_logCat) << getUid().toString() << "Location header:" << redirect;
    }

    m_url = QUrl(redirect.toString());
    qCDebug(m_logCat) << getUid().toString() << "Following redirect to" << m_url.toString();
    if (++m_redirectCount > 10) {
        qCWarning(m_logCat) << getUid().toString() << "Too many redirects for" << m_url.toString();
        m_sink->abort();
        emitFailed(tr("Too many redirects"));
        return true;
    }
    executeTask();

    return true;
}

void Request::handleAutoRetry(int64_t delay)
{
    m_retryCount++;
    if (delay > 60 || m_retryCount > 4) {
        /* 1 minute is too long to wait for retry, fail for now */
        auto retryAfter = QDateTime::currentDateTime().addSecs(delay);
        emitFailed(tr("Request Rate Limited for %n second(s): Retry After %1", "seconds", static_cast<int>(delay))
                       .arg(retryAfter.toLocalTime().toString(QLocale::system().dateTimeFormat(QLocale::ShortFormat))));
        return;
    }
    qCDebug(m_logCat) << getUid().toString() << "Retyring Request in" << delay << "seconds";
    setStatus(tr("Rate Limited: Waiting %n second(s)", "seconds", static_cast<int>(delay)));
    m_retryTimer.setTimerType(Qt::VeryCoarseTimer);
    m_retryTimer.setSingleShot(true);
    m_retryTimer.setInterval(static_cast<int>(delay) * 1000);
    m_retryTimer.start();
}

void Request::downloadFinished()
{
    // currently waiting for retry
    if (m_retryTimer.isActive()) {
        return;
    }

    // handle HTTP redirection first
    if (handleRedirect()) {
        qCDebug(m_logCat) << getUid().toString() << "Request redirected:" << m_url.toString();
        return;
    }

    // 镜像源请求失败时，回退官方源重试一次（避免镜像缺失资源导致整个请求失败）
    if (m_state == State::Failed && tryFallbackToOfficial()) {
        return;
    }

    // if the download failed before this point ...
    if (m_state == State::Succeeded)  // pretend to succeed so we continue processing :)
    {
        qCDebug(m_logCat) << getUid().toString() << "Request failed but we are allowed to proceed:" << m_url.toString();
        m_sink->abort();
        emit succeeded();
        emit finished();
        return;
    }
    if (m_state == State::Failed) {
        qCDebug(m_logCat) << getUid().toString() << "Request failed in previous step:" << m_url.toString();
        m_sink->abort();
        m_failReason = m_reply->errorString();
        emit failed(m_reply->errorString());
        emit finished();
        return;
    }
    if (m_state == State::AbortedByUser) {
        qCDebug(m_logCat) << getUid().toString() << "Request aborted in previous step:" << m_url.toString();
        m_sink->abort();
        emit aborted();
        emit finished();
        return;
    }

    // make sure we got all the remaining data, if any
    auto data = m_reply->readAll();
    if (!data.isEmpty()) {
        qCDebug(m_logCat) << getUid().toString() << "Writing extra" << data.size() << "bytes";
        auto result = m_sink->write(data);
        if (!result) {
            qCDebug(m_logCat) << getUid().toString() << "Request failed to write:" << m_url.toString();
            m_sink->abort();
            emitFailed(result.error());
            return;
        }
    }

    // otherwise, finalize the whole graph
    auto result = m_sink->finalize(*m_reply);
    if (!result) {
        qCDebug(m_logCat) << getUid().toString() << "Request failed to finalize:" << m_url.toString();
        m_sink->abort();
        emitFailed(result.error());
        return;
    }

    qCDebug(m_logCat) << getUid().toString() << "Request succeeded:" << m_url.toString();
#ifdef LAUNCHER_APPLICATION
    if (m_usingMcim) {
        noteMcimSuccess(m_officialUrl);
    }
#endif
    emitSucceeded();
}

void Request::downloadReadyRead()
{
    if (m_state == State::Running) {
        auto data = m_reply->readAll();
        auto result = m_sink->write(data);
        if (replyStatusCode() >= 400) {
            m_errorResponse.append(data);
        }
        if (!result) {
            m_state = Task::State::Failed;
            m_failReason = result.error();
            qCCritical(m_logCat) << getUid().toString() << "Failed to process response chunk:" << m_failReason;
        }
        // qDebug() << "Request" << m_url.toString() << "gained" << data.size() << "bytes";
    } else {
        qCCritical(m_logCat) << getUid().toString() << "Cannot write download data! illegal status" << m_status;
    }
}

auto Request::abort() -> bool
{
    m_retryTimer.stop();
    m_state = State::AbortedByUser;
    if (m_segmentedDownload) {
        finishSegmentedDownload(tr("Aborted"));
        return true;
    }
    if (m_reply && !m_reply->isFinished()) {
        disconnect(m_reply.get(), &QNetworkReply::errorOccurred, nullptr, nullptr);
        m_reply->abort();
    } else {
        emit aborted();
        emit finished();
    }
    return true;
}

void Request::startSegmentedDownload(const QNetworkRequest& baseRequest)
{
    setStatus(tr("Probing %1").arg(StringUtils::truncateUrlHumanFriendly(m_url, 80)));

    QNetworkRequest probeRequest(baseRequest);
    probeRequest.setRawHeader("Range", "bytes=0-0");
    probeRequest.setTransferTimeout(segmentTransferTimeoutMs());
    m_segBaseRequest = baseRequest;

    auto* reply = m_network->get(probeRequest);
    m_reply.reset(reply);
    connect(reply, &QNetworkReply::sslErrors, this, &Request::sslErrors);
    connect(reply, &QNetworkReply::finished, this, &Request::probeFinished);
}

void Request::probeFinished()
{
    if (!m_reply) {
        return;
    }

    const int status = m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const auto networkError = m_reply->error();
    qint64 total = -1;
    if (status == 206) {
        const auto contentRange = m_reply->rawHeader("Content-Range");
        const int slash = contentRange.lastIndexOf('/');
        if (slash >= 0) {
            total = contentRange.mid(slash + 1).toLongLong();
        }
    }

    auto* probeReply = m_reply.release();
    probeReply->deleteLater();

    if (getState() == Task::State::AbortedByUser) {
        emitAborted();
        return;
    }

    if (networkError != QNetworkReply::NoError || status != 206 || total < kMinSegmentedSize) {
        // 服务器不支持 Range 或文件太小，退回普通单连接下载
        qCDebug(m_logCat) << getUid().toString() << "Falling back to single-connection download for" << m_url.toString();
        m_options.setFlag(Option::MultiThreaded, false);
        executeTask();
        return;
    }

    m_segTotalSize = total;
    m_segReceived = 0;
    m_segmentedDownload = true;

    auto* fileSink = dynamic_cast<FileSink*>(m_sink.get());
    const QString targetPath = fileSink != nullptr ? fileSink->filename() : QString();
    if (targetPath.isEmpty()) {
        finishSegmentedDownload(tr("Cannot determine the download target"));
        return;
    }

    m_segTempPath = targetPath + ".segpart";
    {
        QFile tempFile(m_segTempPath);
        if (!tempFile.open(QIODevice::ReadWrite)) {
            finishSegmentedDownload(tr("Could not open %1 for writing: %2").arg(m_segTempPath, tempFile.errorString()));
            return;
        }
        if (!tempFile.resize(total)) {
            finishSegmentedDownload(tr("Could not allocate %1 bytes for the download").arg(total));
            return;
        }
    }

    int segments = 8;
#ifdef LAUNCHER_APPLICATION
    const int configured = APPLICATION->settings()->get("DownloadThreads").toInt();
    if (configured == 1) {
        // 设为 1 表示禁用分段下载，回到普通单连接
        m_options.setFlag(Option::MultiThreaded, false);
        executeTask();
        return;
    }
    if (configured > 0) {
        segments = configured;
    }
#endif
    segments = std::clamp<int>(segments, 1, kMaxSegments);
    segments = std::min<int>(segments, static_cast<int>(std::max<qint64>(1, m_segTotalSize / kMinSegmentSize)));

    m_segments.clear();
    for (int i = 0; i < segments; i++) {
        m_segments.push_back(std::make_unique<Segment>());
        auto& segment = *m_segments.back();
        segment.start = m_segTotalSize * i / segments;
        segment.end = (i == segments - 1) ? m_segTotalSize - 1 : m_segTotalSize * (i + 1) / segments - 1;
        segment.file = std::make_unique<QFile>(m_segTempPath);
        if (!segment.file->open(QIODevice::ReadWrite) || !segment.file->seek(segment.start)) {
            finishSegmentedDownload(tr("Could not open %1 for writing").arg(m_segTempPath));
            return;
        }

        QNetworkRequest segmentRequest(m_segBaseRequest);
        segmentRequest.setRawHeader("Range",
                                    QStringLiteral("bytes=%1-%2").arg(segment.start).arg(segment.end).toUtf8());
        segmentRequest.setTransferTimeout(segmentTransferTimeoutMs());

        segment.reply = m_network->get(segmentRequest);
        connect(segment.reply, &QNetworkReply::sslErrors, this, &Request::sslErrors);
        const int index = i;
        connect(segment.reply, &QNetworkReply::readyRead, this, [this, index] { segmentReadyRead(index); });
        connect(segment.reply, &QNetworkReply::finished, this, [this, index] { segmentFinished(index); });
    }

    setStatus(tr("Downloading %1 with %2 connections")
                  .arg(StringUtils::truncateUrlHumanFriendly(m_url, 60))
                  .arg(segments));
}

void Request::segmentReadyRead(int index)
{
    if (m_segFinishing || !m_segmentedDownload) {
        return;
    }
    if (index < 0 || index >= static_cast<int>(m_segments.size())) {
        return;
    }
    auto& segment = *m_segments[static_cast<size_t>(index)];
    if (segment.reply == nullptr || !segment.reply->isOpen()) {
        return;
    }

    const auto data = segment.reply->readAll();
    if (data.isEmpty()) {
        return;
    }
    if (segment.file->write(data) != data.size()) {
        finishSegmentedDownload(tr("Failed to write the downloaded data to disk"));
        return;
    }

    segment.received += data.size();
    m_segReceived += data.size();
    setProgress(m_segReceived, m_segTotalSize);
}

void Request::segmentFinished(int index)
{
    if (m_segFinishing || !m_segmentedDownload) {
        return;
    }
    if (index < 0 || index >= static_cast<int>(m_segments.size())) {
        return;
    }
    auto& segment = *m_segments[static_cast<size_t>(index)];
    auto* reply = segment.reply;
    if (reply == nullptr) {
        return;
    }
    // 先置空，避免下面的 abort/finish 触发重入时重复处理同一个 reply
    segment.reply = nullptr;

    if (reply->isOpen()) {
        const auto data = reply->readAll();
        if (!data.isEmpty()) {
            if (segment.file->write(data) != data.size()) {
                segment.file->close();
                reply->disconnect(this);
                reply->deleteLater();
                finishSegmentedDownload(tr("Failed to write the downloaded data to disk"));
                return;
            }
            segment.received += data.size();
            m_segReceived += data.size();
            setProgress(m_segReceived, m_segTotalSize);
        }
    }

    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const auto networkError = reply->error();
    const QString networkErrorString = reply->errorString();

    segment.file->flush();
    segment.file->close();
    reply->disconnect(this);
    reply->deleteLater();

    if (networkError != QNetworkReply::NoError || status != 206) {
        // 连接被重置 / 超时 / 服务端提前关闭都属于可重试错误；只有明确的 403 / 404 才直接判失败
        const bool fatalStatus = (status == 403 || status == 404);
        if (!fatalStatus && retrySegment(index)) {
            return;
        }
        finishSegmentedDownload(
            tr("Segment %1 failed (HTTP %2: %3)").arg(index + 1).arg(status).arg(networkErrorString));
        return;
    }
    if (segment.received != (segment.end - segment.start + 1)) {
        if (retrySegment(index)) {
            return;
        }
        finishSegmentedDownload(tr("Segment %1 is incomplete").arg(index + 1));
        return;
    }

    if (allSegmentsDone()) {
        finishSegmentedDownload({});
    }
}

bool Request::retrySegment(int index)
{
    if (m_segFinishing || !m_segmentedDownload) {
        return false;
    }
    if (index < 0 || index >= static_cast<int>(m_segments.size())) {
        return false;
    }

    auto& segment = *m_segments[static_cast<size_t>(index)];
    if (segment.retries >= kMaxSegmentRetries) {
        return false;
    }
    if (segment.received >= segment.end - segment.start + 1) {
        return false;
    }

    // 从已经写盘的位置续传，而不是从头再来
    const qint64 resumeFrom = segment.start + segment.received;
    segment.retries++;
    segment.pendingRetry = true;

    const int delayMs = std::min(1000 * segment.retries, 8000);
    qCDebug(m_logCat) << getUid().toString() << "Retrying segment" << (index + 1) << "from byte" << resumeFrom << "in"
                      << delayMs << "ms (attempt" << segment.retries << ")";

    QTimer::singleShot(delayMs, this, [this, index, resumeFrom] {
        if (m_segFinishing || !m_segmentedDownload) {
            return;
        }
        if (index < 0 || index >= static_cast<int>(m_segments.size())) {
            return;
        }
        auto& seg = *m_segments[static_cast<size_t>(index)];
        seg.pendingRetry = false;
        if (seg.reply != nullptr) {
            return;
        }
        if (!seg.file->open(QIODevice::ReadWrite) || !seg.file->seek(resumeFrom)) {
            finishSegmentedDownload(tr("Could not reopen the temporary file for segment %1").arg(index + 1));
            return;
        }

        QNetworkRequest segmentRequest(m_segBaseRequest);
        segmentRequest.setRawHeader("Range", QStringLiteral("bytes=%1-%2").arg(resumeFrom).arg(seg.end).toUtf8());
        segmentRequest.setTransferTimeout(segmentTransferTimeoutMs());

        seg.reply = m_network->get(segmentRequest);
        connect(seg.reply, &QNetworkReply::sslErrors, this, &Request::sslErrors);
        connect(seg.reply, &QNetworkReply::readyRead, this, [this, index] { segmentReadyRead(index); });
        connect(seg.reply, &QNetworkReply::finished, this, [this, index] { segmentFinished(index); });
    });

    return true;
}

bool Request::allSegmentsDone() const
{
    if (m_segReceived < m_segTotalSize) {
        return false;
    }
    return std::all_of(m_segments.begin(), m_segments.end(),
                       [](const auto& segment) { return segment->reply == nullptr && !segment->pendingRetry; });
}

void Request::finishSegmentedDownload(const QString& error)
{
    if (m_segFinishing) {
        return;
    }
    m_segFinishing = true;

    for (auto& segment : m_segments) {
        if (segment->reply != nullptr) {
            auto* reply = segment->reply;
            // 先置空并断开，abort() 会同步触发 finished，避免回调重入
            segment->reply = nullptr;
            reply->disconnect(this);
            reply->abort();
            reply->deleteLater();
        }
        if (segment->file && segment->file->isOpen()) {
            segment->file->close();
        }
    }

    const bool aborted = getState() == Task::State::AbortedByUser;
    m_segmentedDownload = false;

    if (error.isEmpty() && !aborted && m_segReceived == m_segTotalSize && !m_segTempPath.isEmpty()) {
        auto* fileSink = dynamic_cast<FileSink*>(m_sink.get());
        const QString targetPath = fileSink != nullptr ? fileSink->filename() : QString();
        m_sink->abort();
        if (!targetPath.isEmpty()) {
            QFile::remove(targetPath);
            if (QFile::rename(m_segTempPath, targetPath)) {
                m_segFinishing = false;
                emitSucceeded();
                return;
            }
        }
        QFile::remove(m_segTempPath);
        m_segFinishing = false;
        emitFailed(tr("Failed to move the downloaded file into place"));
        return;
    }

    m_sink->abort();
    if (!m_segTempPath.isEmpty()) {
        QFile::remove(m_segTempPath);
    }

    m_segFinishing = false;
    if (aborted) {
        emitAborted();
        return;
    }
    emitFailed(error.isEmpty() ? tr("Segmented download incomplete") : error);
}

int Request::replyStatusCode() const
{
    return m_reply ? m_reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() : -1;
}

QNetworkReply::NetworkError Request::error() const
{
    return m_reply ? m_reply->error() : QNetworkReply::NoError;
}

QUrl Request::url() const
{
    return m_url;
}

QString Request::errorString() const
{
    return m_reply ? m_reply->errorString() : "";
}

void Request::enableAutoRetry(bool enable)
{
    if (enable) {
        m_options |= Option::AutoRetry;
    } else {
        m_options &= ~static_cast<std::uint8_t>(Option::AutoRetry);
    }
}

QNetworkReply* Request::getReply(QNetworkRequest& request)
{
    if (m_httpMethod == HttpMethod::Get) {
        Q_ASSERT(std::holds_alternative<std::monostate>(m_postData));
        return m_network->get(request);
    }
    return std::visit(
        [this, &request](const auto& data) -> QNetworkReply* {
            using T = std::remove_cvref_t<decltype(data)>;
            const auto verb = m_httpMethod.toString().toUtf8();
            if constexpr (std::is_same_v<T, QByteArray>) {
                if (m_httpMethod == HttpMethod::Post && !request.hasRawHeader("Content-Type")) {
                    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
                }
                return m_network->sendCustomRequest(request, verb, data);
            } else if constexpr (std::is_same_v<T, ByteArrayFactory>) {
                if (m_httpMethod == HttpMethod::Post && !request.hasRawHeader("Content-Type")) {
                    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
                }
                auto body = data();
                if (!body) {
                    emitFailed(body.error());
                    return nullptr;
                }
                return m_network->sendCustomRequest(request, verb, body.value());

            } else if constexpr (std::is_same_v<T, std::monostate>) {
                return m_network->sendCustomRequest(request, verb);
            } else if constexpr (std::is_same_v<T, DeviceFactory>) {
                auto payload = data();
                if (!payload) {
                    emitFailed(payload.error());
                    return nullptr;
                }
                auto device = payload.value();
                if (device != nullptr) {
                    device->setParent(this);
                }
                return m_network->sendCustomRequest(request, verb, device);
            } else if constexpr (std::is_same_v<T, MultiPartFactory>) {
                auto payload = data();
                if (!payload) {
                    emitFailed(payload.error());
                    return nullptr;
                }
                auto multiPart = payload.value();
                if (multiPart != nullptr) {
                    multiPart->setParent(this);
                }
                return m_network->sendCustomRequest(request, verb, multiPart);
            }
        },
        m_postData);
}

#ifdef LAUNCHER_APPLICATION
auto Request::makeCached(const QUrl& url, MetaEntryPtr entry, Options options) -> Ptr
{
    auto dl = Ptr(new Request(url, options, (QString("CACHE:") + url.toString())));
    auto* md5Node = new ChecksumValidator(QCryptographicHash::Md5);
    auto* cachedNode = new MetaCacheSink(std::move(entry), md5Node, options.testFlag(Option::MakeEternal));
    dl->m_sink.reset(cachedNode);
    return dl;
}
#endif

auto Request::makeByteArray(const QUrl& url, QByteArray postData, Options options) -> std::pair<Ptr, QByteArray*>
{
    auto dl = Ptr(new Request(url, std::move(postData), options));

    auto sink = std::make_unique<ByteArraySink>();
    auto* response = sink->output();
    dl->m_sink = std::move(sink);

    return { dl, response };
}

auto Request::makeByteArray(const QUrl& url, Options options) -> std::pair<Ptr, QByteArray*>
{
    auto dl = Ptr(new Request(url, options));

    auto sink = std::make_unique<ByteArraySink>();
    auto* response = sink->output();
    dl->m_sink = std::move(sink);

    return { dl, response };
}

auto Request::makeFile(const QUrl& url, const QString& path, Options options) -> Ptr
{
    auto dl = Ptr(new Request(url, options, QString("FILE:") + url.toString()));
    dl->m_sink = std::make_unique<FileSink>(path);

    return dl;
}

auto Request::makeCustomRequest(const Spec& spec) -> Ptr
{
    return Ptr(new Request(spec));
}

}  // namespace Net
