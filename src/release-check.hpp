#pragma once

#include <QByteArray>
#include <QString>
#include <stop_token>

namespace censor {

enum class ReleaseState { unavailable, noStable, current, newer };
struct ReleaseCheck {
	ReleaseState state = ReleaseState::unavailable;
	QString tag;
	QByteArray digest;
};

ReleaseCheck selectRelease(const QByteArray &json, const QString &installed);
ReleaseCheck checkReleases();
bool publisherConfigured();
bool trustedPackage(const QString &path, const QString &version, const QByteArray &digest, const QByteArray &certificate);
QString stageUpdate(const ReleaseCheck &release, const QString &folder, std::stop_token cancel);

} // namespace censor
