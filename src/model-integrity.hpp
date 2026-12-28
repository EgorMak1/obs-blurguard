#pragma once

#include <Windows.h>
#include <bcrypt.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string_view>

namespace censor {

inline void verifyModel(const std::filesystem::path &path, bool fast)
{
	constexpr std::string_view expectedFast = "c15d8273adad2d0a92f014cc69ab2d6c311a06777a55545f2c4eb46f51911f0f";
	constexpr std::string_view expectedDetail = "04fe3d77980780c1f8297dc6d7f942fd5b3abe6942a188f742a85241e4f634eb";
	struct Hash {
		BCRYPT_HASH_HANDLE handle{};
		~Hash()
		{
			if (handle)
				BCryptDestroyHash(handle);
		}
	} hash;
	if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash.handle, nullptr, 0, nullptr, 0, 0) < 0)
		throw std::runtime_error("could not initialize model integrity check");
	std::ifstream file(path, std::ios::binary);
	if (!file)
		throw std::runtime_error("model file could not be opened");
	std::array<unsigned char, 65536> buffer;
	while (file.read(reinterpret_cast<char *>(buffer.data()), buffer.size()) || file.gcount()) {
		if (BCryptHashData(hash.handle, buffer.data(), static_cast<ULONG>(file.gcount()), 0) < 0)
			throw std::runtime_error("could not hash model file");
	}
	std::array<unsigned char, 32> digest{};
	if (file.bad() || !file.eof() ||
	    BCryptFinishHash(hash.handle, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0)
		throw std::runtime_error("could not read model file");
	const auto expected = fast ? expectedFast : expectedDetail;
	constexpr char hex[] = "0123456789abcdef";
	for (std::size_t i = 0; i < digest.size(); ++i)
		if (expected[i * 2] != hex[digest[i] >> 4] || expected[i * 2 + 1] != hex[digest[i] & 15])
			throw std::runtime_error("model SHA-256 does not match the verified release");
}

} // namespace censor
