#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace RTE {

	/// Holds the contents of files that were read ahead of time on background threads during module loading, so they don't have to be read from disk again when they're needed.
	/// File paths are relative to the working directory, in the same form ContentFile uses (e.g. "Mods/Example.rte/Images/Sprite.png").
	/// Each file's contents can only be taken once, after which they're removed from the cache, since loaded files are cached elsewhere (e.g. ContentFile's bitmap cache).
	class PrefetchedFileCache {

	public:
		/// Enables or disables the cache. While disabled, added files are discarded. Disabling also clears the cache, freeing its memory.
		/// @param enable Whether to enable the cache or not.
		static void SetEnabled(bool enable) {
			std::lock_guard<std::mutex> lock(s_Mutex);
			s_Enabled = enable;
			if (!enable) {
				s_Files.clear();
				s_CachedByteCount = 0;
			}
		}

		/// Adds a file's contents to the cache, if the cache is enabled.
		/// @param filePath The path of the file, relative to the working directory.
		/// @param fileData The contents of the file. Ownership is transferred.
		static void Add(const std::string& filePath, std::vector<char>&& fileData) {
			std::lock_guard<std::mutex> lock(s_Mutex);
			if (!s_Enabled) {
				return;
			}
			const size_t fileSize = fileData.size();
			if (s_Files.try_emplace(filePath, std::move(fileData)).second) {
				s_CachedByteCount += fileSize;
				if (s_CachedByteCount > s_PeakCachedByteCount) {
					s_PeakCachedByteCount = s_CachedByteCount;
				}
			}
		}

		/// Takes a file's contents out of the cache, if it's there.
		/// @param filePath The path of the file, relative to the working directory.
		/// @param outFileData The vector to move the file's contents into.
		/// @return Whether the file was in the cache.
		static bool Take(const std::string& filePath, std::vector<char>& outFileData) {
			std::lock_guard<std::mutex> lock(s_Mutex);
			if (!s_Enabled) {
				return false;
			}
			if (auto fileEntry = s_Files.find(filePath); fileEntry != s_Files.end()) {
				outFileData = std::move(fileEntry->second);
				s_CachedByteCount -= outFileData.size();
				s_Files.erase(fileEntry);
				s_HitCount++;
				return true;
			}
			s_MissCount++;
			return false;
		}

		/// Removes all cached files in a directory, e.g. the leftover files of a module that finished loading, so they don't take up memory.
		/// @param directoryPath The path of the directory, relative to the working directory, ending with a '/'.
		static void RemoveDirectory(const std::string& directoryPath) {
			std::lock_guard<std::mutex> lock(s_Mutex);
			for (auto fileEntry = s_Files.begin(); fileEntry != s_Files.end();) {
				if (fileEntry->first.starts_with(directoryPath)) {
					s_CachedByteCount -= fileEntry->second.size();
					fileEntry = s_Files.erase(fileEntry);
				} else {
					++fileEntry;
				}
			}
		}

		/// Gets how many times a file was taken from the cache.
		/// @return The number of cache hits.
		static uint64_t GetHitCount() { return s_HitCount; }

		/// Gets how many times a file wasn't in the cache when it was asked for.
		/// @return The number of cache misses.
		static uint64_t GetMissCount() { return s_MissCount; }

		/// Gets the largest total size of the cached files at any one time.
		/// @return The peak cache size, in bytes.
		static size_t GetPeakCachedByteCount() {
			std::lock_guard<std::mutex> lock(s_Mutex);
			return s_PeakCachedByteCount;
		}

	private:
		inline static std::mutex s_Mutex; //!< Mutex to ensure multiple threads aren't accessing the cache at the same time.
		inline static bool s_Enabled = false; //!< Whether the cache is enabled.
		inline static std::unordered_map<std::string, std::vector<char>> s_Files; //!< The cached file contents, keyed by file path relative to the working directory.
		inline static size_t s_CachedByteCount = 0; //!< The total size of the cached files.
		inline static size_t s_PeakCachedByteCount = 0; //!< The largest total size of the cached files at any one time.
		inline static std::atomic<uint64_t> s_HitCount = 0; //!< How many times a file was taken from the cache.
		inline static std::atomic<uint64_t> s_MissCount = 0; //!< How many times a file wasn't in the cache when it was asked for.
	};
} // namespace RTE
