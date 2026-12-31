#include "release-check.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QVersionNumber>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>

#include <windows.h>
#include <winhttp.h>
#include <wintrust.h>
#include <softpub.h>
#include <memory>

namespace censor {

ReleaseCheck selectRelease(const QByteArray &json, const QString &installed)
{
	const auto releases = QJsonDocument::fromJson(json);
	if (!releases.isArray())
		return {};
	const QRegularExpression stable(QStringLiteral(R"(\Av?(0|[1-9][0-9]{0,8})\.(0|[1-9][0-9]{0,8})\.(0|[1-9][0-9]{0,8})\z)"));
	QVersionNumber highest;
	QString tag;
	QByteArray digest;
	for (const auto &item : releases.array()) {
		const auto release = item.toObject();
		if (!release["draft"].isBool() || !release["prerelease"].isBool() || !release["tag_name"].isString())
			return {};
		const auto name = release["tag_name"].toString();
		if (release["draft"].toBool() || release["prerelease"].toBool() || !stable.match(name).hasMatch())
			continue;
		const auto version = QVersionNumber::fromString(name.mid(name.startsWith('v') ? 1 : 0));
		if (highest.isNull() || version > highest) {
			highest = version;
			tag = name;
			digest.clear();
			const auto installer = "BlurGuard-Setup-" + version.toString() + ".exe";
			for (const auto &asset : release["assets"].toArray()) {
				const auto fields = asset.toObject();
				if (fields["name"].toString() != installer)
					continue;
				const auto value = fields["digest"].toString();
				if (QRegularExpression(QStringLiteral(R"(\Asha256:[0-9a-fA-F]{64}\z)")).match(value).hasMatch())
					digest = QByteArray::fromHex(value.mid(7).toLatin1());
			}
		}
	}
	if (highest.isNull())
		return {ReleaseState::noStable, {}};
	const auto local = QVersionNumber::fromString(installed.section('-', 0, 0));
	if (local.segmentCount() != 3)
		return {};
	const bool newer = highest > local || (highest == local && installed.contains('-'));
	return {newer ? ReleaseState::newer : ReleaseState::current, tag, digest};
}

static QByteArray download(const wchar_t *server, const wchar_t *resource, bool package, std::stop_token cancel = {})
{
	// No identity, installation details, request body, cookies or credentials.
	using Handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
	Handle session(WinHttpOpen(L"BlurGuard", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0), WinHttpCloseHandle);
	if (!session || !WinHttpSetTimeouts(session.get(), 3000, 3000, 3000, 5000))
		return {};
	Handle host(WinHttpConnect(session.get(), server, INTERNET_DEFAULT_HTTPS_PORT, 0), WinHttpCloseHandle);
	if (!host)
		return {};
	Handle request(WinHttpOpenRequest(host.get(), L"GET", resource,
					  nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE), WinHttpCloseHandle);
	DWORD disabled = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
	if (!package)
		disabled |= WINHTTP_DISABLE_REDIRECTS;
	DWORD redirects = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
	if (!request || !WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disabled, sizeof(disabled)) ||
	    (package && !WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirects, sizeof(redirects))) ||
	    !WinHttpSendRequest(request.get(), package ? L"Accept: application/octet-stream\r\n" : L"Accept: application/vnd.github+json\r\n",
				DWORD(-1), nullptr, 0, 0, 0) ||
	    !WinHttpReceiveResponse(request.get(), nullptr))
		return {};
	DWORD status = 0, size = sizeof(status);
	if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr,
				 &status, &size, nullptr) || status != 200)
		return {};
	QByteArray body;
	const auto started = GetTickCount64();
	while (!cancel.stop_requested() && GetTickCount64() - started < (package ? 60000 : 8000)) {
		char block[16384];
		DWORD count = 0;
		if (!WinHttpReadData(request.get(), block, sizeof(block), &count))
			return {};
		if (!count)
			return body;
		if (body.size() + count > (package ? 128 : 4) * 1024 * 1024)
			return {};
		body.append(block, count);
	}
	return {};
}

ReleaseCheck checkReleases()
{
	return selectRelease(download(L"api.github.com", L"/repos/EgorMak1/obs-blurguard/releases?per_page=100", false),
			     QStringLiteral(BG_VERSION));
}

bool publisherConfigured()
{
	return QByteArray::fromHex(BG_PUBLISHER_SHA256).size() == 32;
}

static bool signedBy(const wchar_t *path, const QByteArray &certificate)
{
	WINTRUST_FILE_INFO file{};
	file.cbStruct = sizeof(file);
	file.pcwszFilePath = path;
	WINTRUST_DATA trust{};
	trust.cbStruct = sizeof(trust);
	trust.dwUIChoice = WTD_UI_NONE;
	trust.dwUnionChoice = WTD_CHOICE_FILE;
	trust.pFile = &file;
	trust.dwStateAction = WTD_STATEACTION_VERIFY;
	trust.dwProvFlags = WTD_REVOCATION_CHECK_CHAIN_EXCLUDE_ROOT;
	GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
	const auto status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &trust);
	bool match = false;
	if (status == ERROR_SUCCESS && trust.hWVTStateData) {
		const auto library = GetModuleHandleW(L"wintrust.dll");
		const auto data = reinterpret_cast<decltype(&WTHelperProvDataFromStateData)>(
			GetProcAddress(library, "WTHelperProvDataFromStateData"));
		const auto signer = reinterpret_cast<decltype(&WTHelperGetProvSignerFromChain)>(
			GetProcAddress(library, "WTHelperGetProvSignerFromChain"));
		auto *provider = data ? data(trust.hWVTStateData) : nullptr;
		auto *chain = provider && signer ? signer(provider, 0, FALSE, 0) : nullptr;
		const auto leaf = chain && chain->csCertChain ? chain->pasCertChain[0].pCert : nullptr;
		if (leaf) {
			const QByteArrayView der(reinterpret_cast<const char *>(leaf->pbCertEncoded), leaf->cbCertEncoded);
			match = QCryptographicHash::hash(der, QCryptographicHash::Sha256) == certificate;
		}
	}
	trust.dwStateAction = WTD_STATEACTION_CLOSE;
	WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &trust);
	return match;
}

bool trustedPackage(const QString &path, const QString &version, const QByteArray &digest, const QByteArray &certificate)
{
	QFile file(path);
	if (digest.size() != 32 || certificate.size() != 32 || !file.open(QIODevice::ReadOnly))
		return false;
	QCryptographicHash hash(QCryptographicHash::Sha256);
	if (!hash.addData(&file) || hash.result() != digest)
		return false;
	const auto native = QDir::toNativeSeparators(path).toStdWString();
	if (!signedBy(native.c_str(), certificate))
		return false;
	const auto size = GetFileVersionInfoSizeW(native.c_str(), nullptr);
	if (!size || size > 1024 * 1024)
		return false;
	QByteArray metadata(size, 0);
	if (!GetFileVersionInfoW(native.c_str(), 0, size, metadata.data()))
		return false;
	void *languages{};
	UINT length{};
	if (!VerQueryValueW(metadata.data(), L"\\VarFileInfo\\Translation", &languages, &length) || length < 4)
		return false;
	const auto *pair = static_cast<const WORD *>(languages);
	const auto entry = [&](const QString &field) {
		const auto key = QStringLiteral("\\StringFileInfo\\%1%2\\%3")
			.arg(pair[0], 4, 16, QChar('0')).arg(pair[1], 4, 16, QChar('0')).arg(field).toStdWString();
		void *value{};
		UINT chars{};
		return VerQueryValueW(metadata.data(), key.c_str(), &value, &chars) && chars
			? QString::fromWCharArray(static_cast<const wchar_t *>(value), chars - 1) : QString{};
	};
	return entry("ProductName") == "BlurGuard" && entry("FileDescription") == "BlurGuard Setup" &&
	       entry("ProductVersion") == version;
}

QString stageUpdate(const ReleaseCheck &release, const QString &folder, std::stop_token cancel)
{
	if (!publisherConfigured() || release.state != ReleaseState::newer || release.digest.size() != 32 ||
	    !QRegularExpression(QStringLiteral(R"(\Av?[0-9]+\.[0-9]+\.[0-9]+\z)")).match(release.tag).hasMatch())
		return {};
	const auto version = release.tag.mid(release.tag.startsWith('v') ? 1 : 0);
	const auto name = "BlurGuard-Setup-" + version + ".exe";
	const auto route = ("/EgorMak1/obs-blurguard/releases/download/" + release.tag + "/" + name).toStdWString();
	const auto bytes = download(L"github.com", route.c_str(), true, cancel);
	if (bytes.isEmpty() || cancel.stop_requested() || !QDir().mkpath(folder))
		return {};
	QTemporaryDir staging(folder + "/package-XXXXXX");
	if (!staging.isValid())
		return {};
	QFile partial(staging.filePath("pending.part"));
	if (!partial.open(QIODevice::WriteOnly | QIODevice::NewOnly) || partial.write(bytes) != bytes.size() || !partial.flush())
		return {};
	partial.close();
	if (!trustedPackage(partial.fileName(), version, release.digest, QByteArray::fromHex(BG_PUBLISHER_SHA256)) ||
	    cancel.stop_requested() || !partial.rename(staging.filePath(name)))
		return {};
	staging.setAutoRemove(false);
	return staging.path();
}

} // namespace censor
