#include "ContentFile.h"

#include "AudioMan.h"
#include "PresetMan.h"
#include "ConsoleMan.h"
#include "RTETools.h"
#include "System.h"
#include "LoadingProfiler.h"
#include "PrefetchedFileCache.h"

#include "png.h"
#include "loadpng.h"
#include "fmod/fmod.hpp"
#include "fmod/fmod_errors.h"

#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <vector>

using namespace RTE;

const std::string ContentFile::c_ClassName = "ContentFile";

std::array<std::unordered_map<std::string, BITMAP*>, ContentFile::BitDepths::BitDepthCount> ContentFile::s_LoadedBitmaps;
std::unordered_map<std::string, SoundHandle> ContentFile::s_LoadedSamples;
std::unordered_map<size_t, std::string> ContentFile::s_PathHashes;

void ContentFile::Clear() {
	m_DataPath.clear();
	m_DataPathExtension.clear();
	m_DataPathWithoutExtension.clear();
	m_DataPathIsImageFile = false;
	m_ReaderPositionFilePath.clear();
	m_ReaderPositionFileLine = 0;
	m_DataModuleID = 0;

	m_ImageFileInfo.fill(-1);
}

int ContentFile::Create(const char* filePath) {
	SetDataPath(filePath);

	return 0;
}

int ContentFile::Create(const ContentFile& reference) {
	m_DataPath = reference.m_DataPath;
	m_DataPathExtension = reference.m_DataPathExtension;
	m_DataPathWithoutExtension = reference.m_DataPathWithoutExtension;
	m_DataModuleID = reference.m_DataModuleID;

	return 0;
}

void ContentFile::FreeAllLoaded() {
	for (int depth = BitDepths::Eight; depth < BitDepths::BitDepthCount; ++depth) {
		for (const auto& [bitmapPath, bitmapPtr]: s_LoadedBitmaps[depth]) {
			destroy_bitmap(bitmapPtr);
		}
	}
}

namespace {
	/// Loads queued sounds into FMOD on a pool of background threads. FMOD's own asynchronous loading uses a single thread, which takes over a minute to get through the sounds of a large mod collection, while loading them on several threads at once scales well.
	class BackgroundSoundLoader {

	public:
		/// Queues a sound to be loaded, starting the loading threads if they aren't running yet.
		/// @param soundHandle The sound to load. Must stay valid until it has been loaded or Stop has been called.
		void Enqueue(SoundHandle* soundHandle) {
			std::scoped_lock<std::mutex> lock(m_Mutex);
			if (m_Stopped) {
				return;
			}
			if (m_Threads.empty()) {
				for (unsigned int threadIndex = 0; threadIndex < GetThreadCount(); ++threadIndex) {
					m_Threads.emplace_back(&BackgroundSoundLoader::LoadQueuedSounds, this);
				}
			}
			m_Queue.emplace_back(soundHandle);
			m_QueueNotEmpty.notify_one();
		}

		/// Stops the loading threads, waiting for any sounds they're loading right now. Sounds still in the queue are left to be loaded when they're first used.
		void Stop() {
			{
				std::scoped_lock<std::mutex> lock(m_Mutex);
				m_Stopped = true;
				m_Queue.clear();
			}
			m_QueueNotEmpty.notify_all();
			for (std::thread& thread: m_Threads) {
				thread.join();
			}
			m_Threads.clear();
		}

		/// Gets how many sounds are waiting to be loaded.
		/// @return The number of sounds in the queue.
		size_t GetQueueSize() {
			std::scoped_lock<std::mutex> lock(m_Mutex);
			return m_Queue.size();
		}

		/// Gets the number of loading threads. Half the CPU's threads, leaving the rest for the game itself, and for reading files ahead of time while modules are loading.
		/// @return The number of loading threads.
		static unsigned int GetThreadCount() { return std::max(std::thread::hardware_concurrency() / 2, 1U); }

	private:
		std::mutex m_Mutex; //!< Mutex for the queue and the stopped flag.
		std::condition_variable m_QueueNotEmpty; //!< Signalled when a sound is queued or the loader is stopped.
		std::deque<SoundHandle*> m_Queue; //!< The sounds waiting to be loaded, in the order they were queued.
		std::vector<std::thread> m_Threads; //!< The loading threads.
		bool m_Stopped = false; //!< Whether the loader has been stopped, after which nothing more is loaded.

		/// The loading threads' function. Loads sounds from the queue until the loader is stopped.
		void LoadQueuedSounds() {
			while (true) {
				SoundHandle* soundHandle = nullptr;
				{
					std::unique_lock<std::mutex> lock(m_Mutex);
					m_QueueNotEmpty.wait(lock, [this]() { return m_Stopped || !m_Queue.empty(); });
					if (m_Stopped) {
						return;
					}
					soundHandle = m_Queue.front();
					m_Queue.pop_front();
				}
				// Does nothing if the sound was already loaded on another thread because it was needed before it got here. Load errors are reported when the sound is first used.
				soundHandle->TryLoad();
			}
		}
	};

	/// Gets the loader for all sounds loaded in the background.
	/// It's never destroyed, so if the game exits without stopping it, e.g. after an abort, its threads aren't destroyed while running, which would terminate the program.
	BackgroundSoundLoader& GetBackgroundSoundLoader() {
		static BackgroundSoundLoader* backgroundSoundLoader = new BackgroundSoundLoader();
		return *backgroundSoundLoader;
	}
} // namespace

bool SoundHandle::TryLoad() {
	State expectedState = State::Queued;
	if (!m_State.compare_exchange_strong(expectedState, State::Loading, std::memory_order_acquire)) {
		return false;
	}
	FMOD::Sound* sound = nullptr;
	const FMOD_RESULT result = g_AudioMan.GetAudioSystem()->createSound(m_Path.c_str(), FMOD_CREATESAMPLE | FMOD_3D, nullptr, &sound);
	m_Sound = (result == FMOD_OK) ? sound : nullptr;
	m_LoadResult = result;
	m_State.store(State::Loaded, std::memory_order_release);
	m_State.notify_all();
	return true;
}

FMOD::Sound* SoundHandle::Get() {
	if (m_State.load(std::memory_order_acquire) != State::Loaded && !TryLoad()) {
		// Another thread is loading it right now.
		m_State.wait(State::Loading, std::memory_order_acquire);
	}
	if (!m_Sound && !m_LoadErrorReported.exchange(true)) {
		g_ConsoleMan.PrintString("ERROR: Failed to create sound because of FMOD error: " + std::string(FMOD_ErrorString(static_cast<FMOD_RESULT>(m_LoadResult))) + ". The path and name were: " + m_Path);
	}
	return m_Sound;
}

void ContentFile::StopBackgroundSoundLoading() {
	GetBackgroundSoundLoader().Stop();
}

size_t ContentFile::GetBackgroundSoundLoadQueueSize() {
	return GetBackgroundSoundLoader().GetQueueSize();
}

unsigned int ContentFile::GetBackgroundSoundLoadingThreadCount() {
	return BackgroundSoundLoader::GetThreadCount();
}

int ContentFile::ReadProperty(const std::string_view& propName, Reader& reader) {
	StartPropertyList(return Serializable::ReadProperty(propName, reader));

	MatchForwards("FilePath") MatchProperty("Path", { SetDataPath(reader.ReadPropValue()); });

	EndPropertyList;
}

int ContentFile::Save(Writer& writer) const {
	Serializable::Save(writer);

	if (!m_DataPath.empty()) {
		writer.NewPropertyWithValue("FilePath", m_DataPath);
	}

	return 0;
}

int ContentFile::GetDataModuleID() const {
	return (m_DataModuleID < 0) ? g_PresetMan.GetModuleIDFromPath(m_DataPath) : m_DataModuleID;
}

void ContentFile::SetDataPath(const std::string& newDataPath) {
	m_DataPath = g_PresetMan.GetFullModulePath(newDataPath);
	m_DataPathExtension = std::filesystem::path(m_DataPath).extension().string();

	RTEAssert(!m_DataPathExtension.empty(), "Failed to find file extension when trying to find file with path and name:\n" + m_DataPath + "\n" + GetFormattedReaderPosition());

	m_DataPathIsImageFile = m_DataPathExtension == ".png" || m_DataPathExtension == ".bmp";

	m_DataPathWithoutExtension = m_DataPath.substr(0, m_DataPath.length() - m_DataPathExtension.length());
	s_PathHashes[GetHash()] = m_DataPath;
	m_DataModuleID = g_PresetMan.GetModuleIDFromPath(m_DataPath);
}

size_t ContentFile::GetHash() const {
	return Hash(m_DataPath);
}

int ContentFile::GetImageFileInfo(ImageFileInfoType infoTypeToGet) {
	bool fetchFileInfo = false;
	for (const int& fileInfoEntry: m_ImageFileInfo) {
		if (fileInfoEntry == -1) {
			fetchFileInfo = true;
			break;
		}
	}
	if (fetchFileInfo) {
		FILE* imageFile = fopen(m_DataPath.c_str(), "rb");
		RTEAssert(imageFile, "Failed to open file prior to reading info of image file with following path and name:\n\n" + m_DataPath + "\n\nThe file may not exist or be corrupt.");

		if (m_DataPathExtension == ".png") {
			ReadAndStorePNGFileInfo(imageFile);
		} else if (m_DataPathExtension == ".bmp") {
			ReadAndStoreBMPFileInfo(imageFile);
		} else {
			RTEAbort("Somehow ended up attempting to read image file info for an unsupported image file type.\nThe file path and name were:\n\n" + m_DataPath);
		}
		fclose(imageFile);
	}
	return m_ImageFileInfo[infoTypeToGet];
}

void ContentFile::ReadAndStorePNGFileInfo(FILE* imageFile) {
	std::array<uint8_t, 8> fileSignature = {};

	// Read the first 8 bytes to then verify they match the PNG file signature which is { 137, 80, 78, 71, 13, 10, 26, 10 } or { '\211', 'P', 'N', 'G', '\r', '\n', '\032', '\n' }.
	fread(fileSignature.data(), sizeof(uint8_t), fileSignature.size(), imageFile);
	if (png_sig_cmp(fileSignature.data(), 0, fileSignature.size()) == 0) {
		png_structp pngReadStruct = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
		png_infop pngInfo = png_create_info_struct(pngReadStruct);

		png_init_io(pngReadStruct, imageFile);
		// Set the PNG reader to skip the first 8 bytes since we already handled them.
		png_set_sig_bytes(pngReadStruct, fileSignature.size());
		png_read_info(pngReadStruct, pngInfo);

		m_ImageFileInfo[ImageFileInfoType::ImageBitDepth] = static_cast<int>(png_get_bit_depth(pngReadStruct, pngInfo));
		m_ImageFileInfo[ImageFileInfoType::ImageWidth] = static_cast<int>(png_get_image_width(pngReadStruct, pngInfo));
		m_ImageFileInfo[ImageFileInfoType::ImageHeight] = static_cast<int>(png_get_image_height(pngReadStruct, pngInfo));

		png_destroy_read_struct(&pngReadStruct, &pngInfo, nullptr);
	} else {
		RTEAbort("Encountered invalid PNG file signature while attempting to read info of image file with following path and name:\n\n" + m_DataPath + "\n\nThe file may be corrupt or is not a PNG file.");
	}
}

void ContentFile::ReadAndStoreBMPFileInfo(FILE* imageFile) {
	std::array<uint8_t, 2> bmpSignature = {0x42, 0x4D}; // { 'B', 'M' }.
	std::array<uint8_t, 2> fileSignature = {};

	// Read the first 2 bytes to then verify they match the BMP file signature.
	fread(fileSignature.data(), sizeof(uint8_t), fileSignature.size(), imageFile);
	if (fileSignature == bmpSignature) {
		std::array<uint8_t, 4> bmpData = {};

		const auto toInt32 = [](uint8_t b0, uint8_t b1, uint8_t b2, uint8_t b3) {
			return (static_cast<int32_t>(b0)) | (static_cast<int32_t>(b1) << 8) | (static_cast<int32_t>(b2) << 16) | (static_cast<int32_t>(b3) << 24);
		};

		// Skip the next 16 bytes. Dimensions data starts at the 18th byte.
		fseek(imageFile, 16, SEEK_CUR);

		fread(bmpData.data(), sizeof(uint8_t), bmpData.size(), imageFile);
		m_ImageFileInfo[ImageFileInfoType::ImageWidth] = toInt32(bmpData[0], bmpData[1], bmpData[2], bmpData[3]);

		fread(bmpData.data(), sizeof(uint8_t), bmpData.size(), imageFile);
		m_ImageFileInfo[ImageFileInfoType::ImageHeight] = toInt32(bmpData[0], bmpData[1], bmpData[2], bmpData[3]);

		// Skip the next 2 bytes. Bit depth data starts at the 28th byte.
		fseek(imageFile, 2, SEEK_CUR);

		// Bit depth is stored as 2 bytes, so ignore the last 2 in the array when converting to int32.
		fread(bmpData.data(), sizeof(uint8_t), bmpData.size(), imageFile);
		m_ImageFileInfo[ImageFileInfoType::ImageBitDepth] = toInt32(bmpData[0], bmpData[1], 0, 0);
	} else {
		RTEAbort("Encountered invalid BMP file signature while attempting to read info of image file with following path and name:\n\n" + m_DataPath + "\n\nThe file may be corrupt or is not a BMP file.");
	}
}

void ContentFile::ReloadAllBitmaps() {
	for (const std::unordered_map<std::string, BITMAP*>& bitmapCache: s_LoadedBitmaps) {
		for (const auto& [filePath, oldBitmap]: bitmapCache) {
			ReloadBitmap(filePath);
		}
	}
	g_ConsoleMan.PrintString("SYSTEM: Sprites reloaded");
}

BITMAP* ContentFile::GetAsBitmap(int conversionMode, bool storeBitmap, const std::string& dataPathToSpecificFrame) {
	if (m_DataPath.empty()) {
		return nullptr;
	}
	BITMAP* returnBitmap = nullptr;
	const int bitDepth = conversionMode == COLORCONV_8_TO_32 ? BitDepths::ThirtyTwo : BitDepths::Eight;
	std::string dataPathToLoad = dataPathToSpecificFrame.empty() ? m_DataPath : dataPathToSpecificFrame;

	if (g_PresetMan.GetReloadEntityPresetCalledThisUpdate()) {
		ReloadBitmap(dataPathToLoad, conversionMode);
	}

	// Check if the file has already been read and loaded from the disk and, if so, use that data.
	std::unordered_map<std::string, BITMAP*>::iterator foundBitmap = s_LoadedBitmaps[bitDepth].find(dataPathToLoad);
	if (storeBitmap && foundBitmap != s_LoadedBitmaps[bitDepth].end()) {
		returnBitmap = (*foundBitmap).second;
	} else {
		if (!System::PathExistsCaseSensitive(dataPathToLoad)) {
			const std::string dataPathWithoutExtension = dataPathToLoad.substr(0, dataPathToLoad.length() - m_DataPathExtension.length());
			const std::string altFileExtension = (m_DataPathExtension == ".png") ? ".bmp" : ".png";

			if (System::PathExistsCaseSensitive(dataPathWithoutExtension + altFileExtension)) {
				g_ConsoleMan.AddLoadWarningLogExtensionMismatchEntry(m_DataPath, GetFormattedReaderPosition(), altFileExtension);
				SetDataPath(m_DataPathWithoutExtension + altFileExtension);
				dataPathToLoad = dataPathWithoutExtension + altFileExtension;
			} else {
				RTEAbort("Failed to find image file with following path and name:\n\n" + dataPathToLoad + " or " + altFileExtension + "\n" + GetFormattedReaderPosition());
			}
		}
		returnBitmap = LoadAndReleaseBitmap(conversionMode, dataPathToLoad); // NOTE: This takes ownership of the bitmap file

		// Insert the bitmap into the map, PASSING OVER OWNERSHIP OF THE LOADED DATAFILE
		if (storeBitmap) {
			s_LoadedBitmaps[bitDepth].try_emplace(dataPathToLoad, returnBitmap);
		}
	}
	return returnBitmap;
}

void ContentFile::GetAsAnimation(std::vector<BITMAP*>& vectorToFill, int frameCount, int conversionMode) {
	if (m_DataPath.empty() || frameCount < 1) {
		return;
	}
	vectorToFill.reserve(frameCount);

	if (frameCount == 1) {
		// Check for 000 in the file name in case it is part of an animation but the FrameCount was set to 1. Do not warn about this because it's normal operation, but warn about incorrect extension.
		if (!System::PathExistsCaseSensitive(m_DataPath)) {
			const std::string altFileExtension = (m_DataPathExtension == ".png") ? ".bmp" : ".png";

			if (System::PathExistsCaseSensitive(m_DataPathWithoutExtension + "000" + m_DataPathExtension)) {
				SetDataPath(m_DataPathWithoutExtension + "000" + m_DataPathExtension);
			} else if (System::PathExistsCaseSensitive(m_DataPathWithoutExtension + "000" + altFileExtension)) {
				g_ConsoleMan.AddLoadWarningLogExtensionMismatchEntry(m_DataPath, GetFormattedReaderPosition(), altFileExtension);
				SetDataPath(m_DataPathWithoutExtension + "000" + altFileExtension);
			}
		}
		vectorToFill.emplace_back(GetAsBitmap(conversionMode));
	} else {
		char framePath[1024];
		for (int frameNum = 0; frameNum < frameCount; ++frameNum) {
			std::snprintf(framePath, sizeof(framePath), "%s%03i%s", m_DataPathWithoutExtension.c_str(), frameNum, m_DataPathExtension.c_str());
			vectorToFill.emplace_back(GetAsBitmap(conversionMode, true, framePath));
		}
	}
}

BITMAP* ContentFile::LoadAndReleaseBitmap(int conversionMode, const std::string& dataPathToSpecificFrame) {
	if (m_DataPath.empty()) {
		return nullptr;
	}
	const std::string dataPathToLoad = dataPathToSpecificFrame.empty() ? m_DataPath : dataPathToSpecificFrame;

	BITMAP* returnBitmap = nullptr;

	PALETTE currentPalette;
	get_palette(currentPalette);

	set_color_conversion((conversionMode == COLORCONV_NONE) ? COLORCONV_MOST : conversionMode);

	std::string fileExtension = std::filesystem::path(dataPathToLoad).extension().generic_string();
	std::transform(fileExtension.begin(), fileExtension.end(), fileExtension.begin(), ::tolower);

	if (fileExtension == ".png") {
		// PNGs are read into memory first and then decoded from there, which is otherwise identical to load_bitmap, so the time spent on file reading and decoding can be profiled separately.
		std::vector<char> fileData;
		bool fileRead = false;
		{
			LoadingProfiler::ScopedTimer profilerTimer(LoadingProfiler::Section::ImageFileReading);
			// Use the file's contents if they were already read by module file prefetching during loading, otherwise read them from disk.
			fileRead = PrefetchedFileCache::Take(dataPathToLoad, fileData) || System::ReadWholeFile(dataPathToLoad, fileData);
		}
		if (fileRead && !fileData.empty()) {
			LoadingProfiler::ScopedTimer profilerTimer(LoadingProfiler::Section::PngDecoding);
			returnBitmap = load_memory_png(fileData.data(), static_cast<int>(fileData.size()), currentPalette);
		}
	} else {
		LoadingProfiler::ScopedTimer profilerTimer(LoadingProfiler::Section::BmpLoading);
		returnBitmap = load_bitmap(dataPathToLoad.c_str(), currentPalette);
	}
	RTEAssert(returnBitmap, "Failed to load image file with following path and name:\n\n" + GetDataPathAndReaderPosition() + "\nThe file may be corrupt, incorrectly converted or saved with unsupported parameters.");
	AddAlphaChannel(returnBitmap);

	return returnBitmap;
}

SoundHandle* ContentFile::GetAsSound(bool abortGameForInvalidSound, bool asyncLoading) {
	if (m_DataPath.empty() || !g_AudioMan.IsAudioEnabled()) {
		return nullptr;
	}
	if (std::unordered_map<std::string, SoundHandle>::iterator foundSound = s_LoadedSamples.find(m_DataPath); foundSound != s_LoadedSamples.end()) {
		SoundHandle* soundHandle = &foundSound->second;
		if (!asyncLoading) {
			// It may still be waiting to be loaded in the background, but it's wanted right away.
			soundHandle->Get();
		}
		return soundHandle;
	}
	return LoadAndReleaseSound(abortGameForInvalidSound, asyncLoading);
}

SoundHandle* ContentFile::LoadAndReleaseSound(bool abortGameForInvalidSound, bool asyncLoading) {
	if (m_DataPath.empty() || !g_AudioMan.IsAudioEnabled()) {
		return nullptr;
	}
	LoadingProfiler::ScopedTimer profilerTimer(LoadingProfiler::Section::SoundLoading);
	if (!System::PathExistsCaseSensitive(m_DataPath)) {
		bool foundAltExtension = false;
		for (const std::string& altFileExtension: c_SupportedAudioFormats) {
			const std::string altDataPathToLoad = m_DataPathWithoutExtension + altFileExtension;
			if (System::PathExistsCaseSensitive(altDataPathToLoad)) {
				g_ConsoleMan.AddLoadWarningLogExtensionMismatchEntry(m_DataPath, GetFormattedReaderPosition(), altFileExtension);
				SetDataPath(altDataPathToLoad);
				foundAltExtension = true;
				break;
			}
		}
		if (!foundAltExtension) {
			std::string errorMessage = "Failed to find audio file with following path and name:\n\n" + m_DataPath + " or any alternative supported file type";
			RTEAssert(!abortGameForInvalidSound, errorMessage + "\n" + GetFormattedReaderPosition());
			g_ConsoleMan.PrintString(errorMessage + ". The file was not loaded!");
			return nullptr;
		}
	}
	if (std::filesystem::file_size(m_DataPath) == 0) {
		const std::string errorMessage = "Failed to create sound because the file was empty. The path and name were: ";
		RTEAssert(!abortGameForInvalidSound, errorMessage + "\n\n" + GetDataPathAndReaderPosition());
		g_ConsoleMan.PrintString("ERROR: " + errorMessage + m_DataPath);
		return nullptr;
	}
	// The path may have changed to one with another extension above, which may already be in the map.
	auto [soundEntry, newSound] = s_LoadedSamples.try_emplace(m_DataPath);
	SoundHandle* soundHandle = &soundEntry->second;
	if (!newSound) {
		return soundHandle;
	}
	soundHandle->m_Path = m_DataPath;

	if (asyncLoading) {
		GetBackgroundSoundLoader().Enqueue(soundHandle);
	} else if (soundHandle->TryLoad() && !soundHandle->m_Sound) {
		const std::string errorMessage = "Failed to create sound because of FMOD error:\n" + std::string(FMOD_ErrorString(static_cast<FMOD_RESULT>(soundHandle->m_LoadResult))) + "\nThe path and name were: ";
		RTEAssert(!abortGameForInvalidSound, errorMessage + "\n\n" + GetDataPathAndReaderPosition());
		g_ConsoleMan.PrintString("ERROR: " + errorMessage + m_DataPath);
		soundHandle->m_LoadErrorReported = true;
	}
	return soundHandle;
}

void ContentFile::ReloadBitmap(const std::string& filePath, int conversionMode) {
	const int bitDepth = (conversionMode == COLORCONV_8_TO_32) ? BitDepths::ThirtyTwo : BitDepths::Eight;

	auto bmpItr = s_LoadedBitmaps[bitDepth].find(filePath);
	if (bmpItr == s_LoadedBitmaps[bitDepth].end()) {
		return;
	}

	PALETTE currentPalette;
	get_palette(currentPalette);
	set_color_conversion((conversionMode == COLORCONV_NONE) ? COLORCONV_MOST : conversionMode);

	BITMAP* loadedBitmap = (*bmpItr).second;
	BITMAP* newBitmap = load_bitmap(filePath.c_str(), currentPalette);
	AddAlphaChannel(newBitmap);
	BITMAP swap;

	std::memcpy(&swap, loadedBitmap, sizeof(BITMAP));
	std::memcpy(loadedBitmap, newBitmap, sizeof(BITMAP));
	std::memcpy(newBitmap, &swap, sizeof(BITMAP));

	destroy_bitmap(newBitmap);
}

void ContentFile::AddAlphaChannel(BITMAP* bitmap) {
	if (!bitmap) {
		return;
	}
	if (bitmap_color_depth(bitmap) != 32) {
		return;
	}
	LoadingProfiler::ScopedTimer profilerTimer(LoadingProfiler::Section::ImageAlphaChannel);
	for (int y = 0; y < bitmap->h; ++y) {
		for (int x = 0; x < bitmap->w; ++x) {
			unsigned long color = _getpixel32(bitmap, x, y);
			if (color != MASK_COLOR_32) {
				_putpixel32(bitmap, x, y, color | (0xFF << 24));
			}
		}
	}
}
