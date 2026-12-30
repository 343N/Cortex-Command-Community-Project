// Suppress compiler warning about unrecognized escape sequence on line 183
#pragma warning(disable : 4129)

#include "PresetMan.h"
#include "DataModule.h"
#include "ContentFile.h"
#include "SceneObject.h"
#include "Loadout.h"
#include "ACraft.h"
#include "LuaMan.h"
// #include "AHuman.h"
// #include "MOPixel.h"
// #include "SLTerrain.h"
// #include "AtomGroup.h"
// #include "Atom.h"

#include "ConsoleMan.h"
#include "SceneMan.h"
#include "LoadingScreen.h"
#include "SettingsMan.h"
#include "System.h"
#include "LoadingProfiler.h"
#include "PrefetchedFileCache.h"
#include "ThreadMan.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <format>
#include <memory>
#include <system_error>
#include <unordered_map>
#include <vector>

using namespace RTE;

namespace {
	/// Counts of what was read by module file prefetching, shared between the background prefetch tasks.
	struct ModulePrefetchStats {
		std::atomic<uint64_t> FileCount = 0; //!< Number of files read.
		std::atomic<uint64_t> ByteCount = 0; //!< Total size of the files read, in bytes.
	};

	/// Reads all the files of a module that are read during module loading (INIs, Lua scripts and images) on background threads and discards their contents.
	/// This warms the OS file cache, so the files are read from memory instead of disk when the module is loaded. Reading many files in parallel is much faster than the main thread reading them one at a time.
	/// @param moduleDirectory The directory of the module to prefetch.
	/// @param prefetchStats The stats to add the read files to.
	/// Uses the priority thread pool, since it has the most threads and nothing else uses it during module loading. Reading files is mostly spent waiting on the disk, so more threads means more parallel reads.
	void PrefetchModuleFiles(const std::string& moduleDirectory, const std::shared_ptr<ModulePrefetchStats>& prefetchStats) {
		g_ThreadMan.GetPriorityThreadPool().push_task([moduleDirectory, prefetchStats]() {
			// Prefetching is best-effort, so any errors are ignored. Exceptions must not escape a thread pool task.
			try {
				std::error_code errorCode;
				for (std::filesystem::recursive_directory_iterator directoryIterator(moduleDirectory, errorCode), end; !errorCode && directoryIterator != end; directoryIterator.increment(errorCode)) {
					if (!directoryIterator->is_regular_file(errorCode)) {
						continue;
					}
					std::string fileExtension = directoryIterator->path().extension().generic_string();
					std::transform(fileExtension.begin(), fileExtension.end(), fileExtension.begin(), ::tolower);
					if (fileExtension != ".ini" && fileExtension != ".lua" && fileExtension != ".png" && fileExtension != ".bmp") {
						continue;
					}
					// Each file gets its own task, so the files are read in parallel by all the threads in the pool.
					g_ThreadMan.GetPriorityThreadPool().push_task([filePath = directoryIterator->path().generic_string(), keepInMemory = fileExtension == ".png" || fileExtension == ".ini", prefetchStats]() {
						try {
							std::vector<char> fileData;
							if (System::ReadWholeFile(filePath, fileData)) {
								prefetchStats->FileCount++;
								prefetchStats->ByteCount += fileData.size();

								// PNGs and INIs are kept in memory, so ContentFile and Reader can use them without reading them from disk again. Other files are only read to get them into the OS file cache.
								const std::string& workingDirectory = System::GetWorkingDirectory();
								if (keepInMemory && filePath.starts_with(workingDirectory)) {
									PrefetchedFileCache::Add(filePath.substr(workingDirectory.length()), std::move(fileData));
								}
							}
						} catch (...) {
						}
					});
				}
			} catch (...) {
			}
		});
	}
} // namespace

const std::array<std::string, 10> PresetMan::c_OfficialModules = {"Base.rte", "Coalition.rte", "Imperatus.rte", "Techion.rte", "Dummy.rte", "Ronin.rte", "Browncoats.rte", "Uzira.rte", "MuIlaak.rte", "Missions.rte"};
const std::array<std::pair<std::string, std::string>, 3> PresetMan::c_UserdataModules = {{{c_UserScenesModuleName, "User Scenes"},
                                                                                          {c_UserConquestSavesModuleName, "Conquest Saves"},
                                                                                          {c_UserScriptedSavesModuleName, "Scripted Activity Saves"}}};

PresetMan::PresetMan() {
	Clear();
}

PresetMan::~PresetMan() {
	Destroy();
}

void PresetMan::Clear() {
	m_pDataModules.clear();
	m_DataModuleIDs.clear();
	m_OfficialModuleCount = 0;
	m_TotalGroupRegister.clear();
	m_LastReloadedEntityPresetInfo.fill("");
	m_ReloadEntityPresetCalledThisUpdate = false;
}

/*
int PresetMan::Save(Writer &writer) const
{
    writer << m_Actors.size();
    for (list<Actor *>::const_iterator itr = m_Actors.begin(); itr != m_Actors.end(); ++itr)
        writer << **itr;

    writer << m_Particles.size();
    for (list<MovableEntity *>::const_iterator itr2 = m_Particles.begin(); itr2 != m_Particles.end(); ++itr2)
        writer << **itr2;

    return 0;
}
*/

void PresetMan::Destroy() {
	for (std::vector<DataModule*>::iterator dmItr = m_pDataModules.begin(); dmItr != m_pDataModules.end(); ++dmItr) {
		delete (*dmItr);
	}

	Clear();
}

bool PresetMan::LoadDataModule(const std::string& moduleName, bool official, bool userdata, const ProgressCallback& progressCallback) {
	if (moduleName.empty()) {
		return false;
	}
	// Make a lowercase-version of the module name so it makes it easier to compare to and find case-agnostically.
	std::string lowercaseName = moduleName;
	std::transform(lowercaseName.begin(), lowercaseName.end(), lowercaseName.begin(), ::tolower);

	// Make sure we don't add the same module twice.
	for (const DataModule* dataModule: m_pDataModules) {
		if (dataModule->GetFileName() == moduleName) {
			return false;
		}
	}

	// Only instantiate it here, because it needs to be in the lists of this before being created.
	DataModule* newModule = new DataModule();

	// Official modules are stacked in the beginning of the vector.
	if (official && !userdata) {
		// Halt if an official module is being loaded after any non-official ones!
		// RTEAssert(m_pDataModules.size() == m_OfficialModuleCount, "Trying to load an official module after a non-official one has been loaded!");

		// Find where the official modules end in the vector.
		std::vector<DataModule*>::iterator moduleItr = m_pDataModules.begin();
		size_t newModuleID = 0;
		for (; newModuleID < m_OfficialModuleCount; ++newModuleID) {
			moduleItr++;
		}
		// Insert into after the last official one.
		m_pDataModules.emplace(moduleItr, newModule);
		m_DataModuleIDs.try_emplace(lowercaseName, newModuleID);
		m_OfficialModuleCount++;
	} else {
		if (userdata) {
			newModule->SetAsUserdata();
		}
		m_pDataModules.emplace_back(newModule);
		m_DataModuleIDs.try_emplace(lowercaseName, m_pDataModules.size() - 1);
	}

	if (newModule->Create(moduleName, progressCallback) < 0) {
		RTEAbort("Failed to find the " + moduleName + " Data Module!");
		return false;
	}
	// Now that all of the module's materials have been added and its material mappings are complete, translate the material indices its materials reference.
	g_SceneMan.ApplyMaterialMappingsToModuleMaterials(GetModuleID(moduleName));
	newModule = nullptr;
	return true;
}

bool PresetMan::LoadAllDataModules() {
	auto moduleLoadTimerStart = std::chrono::steady_clock::now();

	// Profile module loading to help diagnose loading performance. Profiling is disabled again however this function returns.
	LoadingProfiler::Enable();
	struct ProfilerDisabler {
		~ProfilerDisabler() { LoadingProfiler::Disable(); }
	} profilerDisabler;
	const LoadingProfiler::Totals profilerTotalsAtStart = LoadingProfiler::GetTotals();

	// Cache Lua script file contents while loading, since the same scripts are run in multiple Lua states and would otherwise be read from disk each time. The cache is disabled and cleared again however this function returns.
	g_LuaMan.SetScriptFileCachingEnabled(true);
	struct ScriptFileCacheDisabler {
		~ScriptFileCacheDisabler() { g_LuaMan.SetScriptFileCachingEnabled(false); }
	} scriptFileCacheDisabler;

	// Keep prefetched image and INI files in memory while loading, so they don't have to be read from disk when loaded. The cache is disabled and cleared again however this function returns.
	PrefetchedFileCache::SetEnabled(true);
	struct PrefetchedFileCacheDisabler {
		~PrefetchedFileCacheDisabler() { PrefetchedFileCache::SetEnabled(false); }
	} prefetchedFileCacheDisabler;

	// Destroy any possible loaded modules
	Destroy();

	FindAndExtractZippedModules();

	// If a single module is specified, skip loading all other unofficial modules and load specified module only.
	bool loadSingleModule = !m_SingleModuleToLoad.empty() && !IsModuleOfficial(m_SingleModuleToLoad);

	// Gather the unofficial modules up front so the total number of modules to load is known for the overall progress report.
	std::vector<std::string> unofficialModuleNames;
	if (!loadSingleModule) {
		std::vector<std::filesystem::directory_entry> modDirectoryFolders;
		const std::string modDirectory = System::GetWorkingDirectory() + System::GetModDirectory();
		std::copy_if(std::filesystem::directory_iterator(modDirectory), std::filesystem::directory_iterator(), std::back_inserter(modDirectoryFolders),
		             [](auto dirEntry) { return std::filesystem::is_directory(dirEntry); });
		// Load mods in alphabetical order regardless of the case of their folder names, so e.g. "aal.rte" doesn't load after "Zombies.rte". Names that only differ in case are ordered by their exact names, so the order is always the same.
		auto lowercasePath = [](const std::filesystem::directory_entry& directoryEntry) {
			std::string path = directoryEntry.path().generic_string();
			std::transform(path.begin(), path.end(), path.begin(), [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
			return path;
		};
		std::sort(modDirectoryFolders.begin(), modDirectoryFolders.end(), [&lowercasePath](const std::filesystem::directory_entry& lhs, const std::filesystem::directory_entry& rhs) {
			const std::string lhsLowercase = lowercasePath(lhs);
			const std::string rhsLowercase = lowercasePath(rhs);
			return (lhsLowercase != rhsLowercase) ? lhsLowercase < rhsLowercase : lhs.path() < rhs.path();
		});

		for (const std::filesystem::directory_entry& directoryEntry: modDirectoryFolders) {
			std::string directoryEntryPath = directoryEntry.path().generic_string();
			if (directoryEntryPath.ends_with(".rte")) {
				std::string moduleName = directoryEntryPath.substr(directoryEntryPath.find_last_of('/') + 1, std::string::npos);
				if (!g_SettingsMan.IsModDisabled(moduleName) && !IsModuleOfficial(moduleName) && !IsModuleUserdata(moduleName)) {
					unofficialModuleNames.emplace_back(moduleName);
				}
			}
		}
	}

	size_t totalModuleCount = c_OfficialModules.size() + (loadSingleModule ? 1 : unofficialModuleNames.size() + c_UserdataModules.size());
	size_t currentModuleNumber = 0;
	auto toMilliseconds = [](std::chrono::steady_clock::duration duration) { return std::chrono::duration<double, std::milli>(duration).count(); };

	// The order modules will be loaded in, so their files can be prefetched ahead of loading them.
	std::vector<std::string> moduleLoadOrder(c_OfficialModules.begin(), c_OfficialModules.end());
	if (loadSingleModule) {
		moduleLoadOrder.emplace_back(m_SingleModuleToLoad);
	} else {
		moduleLoadOrder.insert(moduleLoadOrder.end(), unofficialModuleNames.begin(), unofficialModuleNames.end());
		for (const auto& [userdataModuleName, userdataModuleFriendlyName]: c_UserdataModules) {
			moduleLoadOrder.emplace_back(userdataModuleName);
		}
	}

	// Prefetch the files of upcoming modules on background threads, staying this many modules ahead of the module being loaded, so their files are already in the OS file cache when they're loaded.
	// Staying only a limited number of modules ahead keeps the prefetched files from being evicted from the cache before they're used.
	constexpr size_t modulePrefetchDistance = 10;
	auto modulePrefetchStats = std::make_shared<ModulePrefetchStats>();
	size_t nextModuleToPrefetch = 0;
	auto prefetchUpcomingModules = [this, &moduleLoadOrder, &modulePrefetchStats, &nextModuleToPrefetch](size_t currentModuleIndex) {
		for (; nextModuleToPrefetch < moduleLoadOrder.size() && nextModuleToPrefetch <= currentModuleIndex + modulePrefetchDistance; ++nextModuleToPrefetch) {
			PrefetchModuleFiles(System::GetWorkingDirectory() + GetFullModulePath(moduleLoadOrder[nextModuleToPrefetch]), modulePrefetchStats);
		}
	};

	// Gets the indices of the profiler sections that were entered between two snapshots, sorted by the time spent in them, largest first.
	auto getSortedProfilerSections = [](const LoadingProfiler::Totals& before, const LoadingProfiler::Totals& after) {
		std::vector<size_t> sectionIndices;
		for (size_t sectionIndex = 0; sectionIndex < LoadingProfiler::c_SectionCount; ++sectionIndex) {
			if (after.Calls[sectionIndex] > before.Calls[sectionIndex]) {
				sectionIndices.emplace_back(sectionIndex);
			}
		}
		std::sort(sectionIndices.begin(), sectionIndices.end(), [&before, &after](size_t lhs, size_t rhs) { return (after.Time[lhs] - before.Time[lhs]) > (after.Time[rhs] - before.Time[rhs]); });
		return sectionIndices;
	};

	// Loads a module while reporting the overall progress, then appends how long the module took to load to the report line and writes it to the loading logs, along with the profiled time of each part of loading.
	auto loadDataModuleWithProgressReport = [this, &totalModuleCount, &currentModuleNumber, &toMilliseconds, &getSortedProfilerSections, &prefetchUpcomingModules](const std::string& moduleName, bool official, bool userdata) {
		++currentModuleNumber;
		prefetchUpcomingModules(currentModuleNumber - 1);
		std::string reportString = "Loading Mod " + std::to_string(currentModuleNumber) + " of " + std::to_string(totalModuleCount) + ": " + moduleName;
		LoadingScreen::LoadingSplashOverallProgressReport(reportString, true);

		const LoadingProfiler::Totals profilerTotalsBefore = LoadingProfiler::GetTotals();
		auto singleModuleLoadTimerStart = std::chrono::steady_clock::now();
		bool loadResult = false;
		{
			// Anything not covered by a more specific profiler section during loading counts towards this one.
			LoadingProfiler::ScopedTimer profilerTimer(LoadingProfiler::Section::Other);
			loadResult = LoadDataModule(moduleName, official, userdata, LoadingScreen::LoadingSplashProgressReport);
		}
		// Free any prefetched files of this module that weren't used while loading it, e.g. images that aren't referenced by any preset.
		PrefetchedFileCache::RemoveDirectory(GetFullModulePath(moduleName) + "/");
		std::chrono::milliseconds singleModuleLoadElapsedTime = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - singleModuleLoadTimerStart);
		const LoadingProfiler::Totals profilerTotalsAfter = LoadingProfiler::GetTotals();

		reportString += " - done in " + std::to_string(singleModuleLoadElapsedTime.count()) + "ms";
		LoadingScreen::LoadingSplashOverallProgressReport(reportString, false);

		std::string logString = reportString;
		for (size_t sectionIndex: getSortedProfilerSections(profilerTotalsBefore, profilerTotalsAfter)) {
			logString += std::format(" | {} {:.1f}ms", LoadingProfiler::GetSectionName(static_cast<LoadingProfiler::Section>(sectionIndex)), toMilliseconds(profilerTotalsAfter.Time[sectionIndex] - profilerTotalsBefore.Time[sectionIndex]));
			if (static_cast<LoadingProfiler::Section>(sectionIndex) != LoadingProfiler::Section::Other) {
				logString += std::format(" ({})", profilerTotalsAfter.Calls[sectionIndex] - profilerTotalsBefore.Calls[sectionIndex]);
			}
		}
		LoadingScreen::WriteToLoadingLogs(logString);
		return loadResult;
	};

	// Load all the official modules first!
	for (const std::string& officialModule: c_OfficialModules) {
		if (!loadDataModuleWithProgressReport(officialModule, true, false)) {
			return false;
		}
	}

	if (loadSingleModule) {
		if (!loadDataModuleWithProgressReport(m_SingleModuleToLoad, false, false)) {
			g_ConsoleMan.PrintString("ERROR: Failed to load DataModule \"" + m_SingleModuleToLoad + "\"! Only official modules were loaded!");
			return false;
		}
	} else {
		for (const std::string& moduleName: unofficialModuleNames) {
			int moduleID = GetModuleID(moduleName);
			// NOTE: LoadDataModule can return false (especially since it may try to load already loaded modules, which is okay) and shouldn't cause stop, so we can ignore its return value here.
			if (moduleID < 0 || moduleID >= GetOfficialModuleCount()) {
				loadDataModuleWithProgressReport(moduleName, false, false);
			}
		}

		// Load userdata modules AFTER all other techs etc are loaded; might be referring to stuff in user mods.
		for (const auto& [userdataModuleName, userdataModuleFriendlyName]: c_UserdataModules) {
			if (!std::filesystem::exists(System::GetWorkingDirectory() + System::GetUserdataDirectory() + userdataModuleName)) {
				bool scanContentsAndIgnoreMissing = userdataModuleName == c_UserScenesModuleName;
				DataModule::CreateOnDiskAsUserdata(userdataModuleName, userdataModuleFriendlyName, scanContentsAndIgnoreMissing, scanContentsAndIgnoreMissing);
			}
			if (!loadDataModuleWithProgressReport(userdataModuleName, false, true)) {
				return false;
			}
		}
	}

	// Sounds keep loading in the background after this, while the game runs. Any that are needed before then are loaded right away instead.
	if (const size_t queuedSoundCount = ContentFile::GetBackgroundSoundLoadQueueSize(); queuedSoundCount > 0) {
		LoadingScreen::WriteToLoadingLogs(std::format("{} sounds are still waiting to be loaded in the background on {} threads", queuedSoundCount, ContentFile::GetBackgroundSoundLoadingThreadCount()));
	}

	// Write out a summary of where all the module loading time went.
	const std::chrono::steady_clock::duration allModulesLoadTime = std::chrono::steady_clock::now() - moduleLoadTimerStart;
	const LoadingProfiler::Totals& profilerTotals = LoadingProfiler::GetTotals();
	LoadingScreen::WriteToLoadingLogs("");
	LoadingScreen::WriteToLoadingLogs(std::format("All modules loaded in {:.0f}ms. Profile of all modules (exclusive time, largest first):", toMilliseconds(allModulesLoadTime)));

	// Time spent outside of any profiler section (e.g. between module loads) is added to the Other section, so all sections add up to the total load time.
	LoadingProfiler::Totals summaryTotals = profilerTotals;
	std::chrono::steady_clock::duration totalProfiledTime = std::chrono::steady_clock::duration::zero();
	for (size_t sectionIndex = 0; sectionIndex < LoadingProfiler::c_SectionCount; ++sectionIndex) {
		totalProfiledTime += profilerTotals.Time[sectionIndex] - profilerTotalsAtStart.Time[sectionIndex];
	}
	summaryTotals.Time[static_cast<size_t>(LoadingProfiler::Section::Other)] += allModulesLoadTime - totalProfiledTime;

	for (size_t sectionIndex: getSortedProfilerSections(profilerTotalsAtStart, summaryTotals)) {
		const std::chrono::steady_clock::duration sectionTime = summaryTotals.Time[sectionIndex] - profilerTotalsAtStart.Time[sectionIndex];
		const double sectionPercentage = 100.0 * toMilliseconds(sectionTime) / toMilliseconds(allModulesLoadTime);
		if (static_cast<LoadingProfiler::Section>(sectionIndex) == LoadingProfiler::Section::Other) {
			LoadingScreen::WriteToLoadingLogs(std::format("\t{:<28} {:>10.1f}ms {:>6.1f}%", LoadingProfiler::GetSectionName(LoadingProfiler::Section::Other), toMilliseconds(sectionTime), sectionPercentage));
		} else {
			const uint64_t sectionCalls = summaryTotals.Calls[sectionIndex] - profilerTotalsAtStart.Calls[sectionIndex];
			LoadingScreen::WriteToLoadingLogs(std::format("\t{:<28} {:>10.1f}ms {:>6.1f}% {:>10} calls {:>10.1f}us/call", LoadingProfiler::GetSectionName(static_cast<LoadingProfiler::Section>(sectionIndex)), toMilliseconds(sectionTime),
			                                              sectionPercentage, sectionCalls, 1000.0 * toMilliseconds(sectionTime) / static_cast<double>(sectionCalls)));
		}
	}
	// Compare the number of Lua script runs to the number of unique scripts, to show how much is spent on running the same scripts again in different Lua states.
	const std::unordered_map<std::string, uint32_t>& luaScriptRunCounts = LoadingProfiler::GetLuaScriptRunCounts();
	uint64_t totalLuaScriptRuns = 0;
	for (const auto& [scriptPath, runCount]: luaScriptRunCounts) {
		totalLuaScriptRuns += runCount;
	}
	const size_t uniqueLuaScripts = luaScriptRunCounts.size();
	LoadingScreen::WriteToLoadingLogs(std::format("Lua script runs: {} runs of {} unique script files ({} repeat runs read from the script file cache, {:.1f} runs per script on average). Most run:", totalLuaScriptRuns, uniqueLuaScripts, totalLuaScriptRuns - uniqueLuaScripts,
	                                              uniqueLuaScripts > 0 ? static_cast<double>(totalLuaScriptRuns) / static_cast<double>(uniqueLuaScripts) : 0.0));

	std::vector<std::pair<std::string, uint32_t>> mostRunLuaScripts(luaScriptRunCounts.begin(), luaScriptRunCounts.end());
	const size_t mostRunLuaScriptsToList = std::min<size_t>(5, mostRunLuaScripts.size());
	std::partial_sort(mostRunLuaScripts.begin(), mostRunLuaScripts.begin() + mostRunLuaScriptsToList, mostRunLuaScripts.end(), [](const auto& lhs, const auto& rhs) { return lhs.second > rhs.second; });
	for (size_t i = 0; i < mostRunLuaScriptsToList; ++i) {
		LoadingScreen::WriteToLoadingLogs(std::format("\t{:>6} runs: {}", mostRunLuaScripts[i].second, mostRunLuaScripts[i].first));
	}

	LoadingScreen::WriteToLoadingLogs(std::format("Background prefetch: read {} files ({:.1f} MB) of {} modules on {} threads, staying {} modules ahead of loading", modulePrefetchStats->FileCount.load(), static_cast<double>(modulePrefetchStats->ByteCount.load()) / 1e6, nextModuleToPrefetch,
	                                              g_ThreadMan.GetPriorityThreadPool().get_thread_count(), modulePrefetchDistance));
	LoadingScreen::WriteToLoadingLogs(std::format("Prefetched file cache (PNGs and INIs): {} files taken from memory, {} read from disk instead, peak cache size {:.1f} MB", PrefetchedFileCache::GetHitCount(), PrefetchedFileCache::GetMissCount(),
	                                              static_cast<double>(PrefetchedFileCache::GetPeakCachedByteCount()) / 1e6));
	LoadingScreen::WriteToLoadingLogs(std::format("Material palette: {} materials share a slot with an identical material, {} redefinitions of a material by the same module reuse its slot, {} were substituted with the closest matching material because the palette was full (see LogLoadingWarning.txt)",
	                                              g_SceneMan.GetIdenticalSharedMaterialCount(), g_SceneMan.GetRedefinedMaterialCount(), g_SceneMan.GetSubstitutedMaterialCount()));
	LoadingScreen::WriteToLoadingLogs(std::format("Working tree scan at startup (not included above): {:.1f}ms, {} entries", toMilliseconds(System::GetWorkingTreeScanTime()), System::GetWorkingTreeSize()));

	if (g_SettingsMan.IsMeasuringModuleLoadTime()) {
		std::chrono::milliseconds moduleLoadElapsedTime = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - moduleLoadTimerStart);
		g_ConsoleMan.PrintString("Module load duration is: " + std::to_string(moduleLoadElapsedTime.count()) + "ms");
	}
	return true;
}

const DataModule* PresetMan::GetDataModule(int whichModule) {
	RTEAssert(whichModule >= 0 && whichModule < (int)m_pDataModules.size(), "Tried to access an out of bounds data module number!");
	return m_pDataModules[whichModule];
}

const std::string PresetMan::GetDataModuleName(int whichModule) {
	RTEAssert(whichModule >= 0 && whichModule < (int)m_pDataModules.size(), "Tried to access an out of bounds data module number!");
	return m_pDataModules[whichModule]->GetFileName();
}

int PresetMan::GetModuleID(std::string moduleName) {
	// Lower-case search name so we can match up against the already-lowercase names in m_DataModuleIDs
	std::transform(moduleName.begin(), moduleName.end(), moduleName.begin(), ::tolower);

	// First pass
	std::map<std::string, size_t>::iterator itr = m_DataModuleIDs.find(moduleName);
	if (itr != m_DataModuleIDs.end())
		return (*itr).second;

	// Try with or without the .rte on the end before giving up
	int dotPos = moduleName.find_last_of('.');
	// Wasnt, so try adding it
	if (dotPos == std::string::npos)
		moduleName = moduleName + System::GetModulePackageExtension();
	// There was ".rte", so try to shave it off the name
	else
		moduleName = moduleName.substr(0, dotPos);

	// Try to find the module again!
	itr = m_DataModuleIDs.find(moduleName);
	if (itr != m_DataModuleIDs.end())
		return (*itr).second;

	/* No need to do this second pass now; we immediately do the case-agnostic search
	    // Add .rte and try to find the module in case-agnostic fashion
	    moduleName += ".rte";
	    std::transform(moduleName.begin(), moduleName.end(), moduleName.begin(), ::tolower);

	    itr = m_DataModuleIDs.find(moduleName);
	    if (itr != m_DataModuleIDs.end())
	        return (*itr).second;

	    // Try with or without the .rte on the end before giving up
	    dotPos = moduleName.find_last_of('.');
	    // Wasnt, so try adding it
	    if (dotPos == string::npos)
	        moduleName = moduleName + System::GetModulePackageExtension();
	    // There was ".rte", so try to shave it off the name
	    else
	        moduleName = moduleName.substr(0, dotPos);

	    // Try to find the module again!
	    itr = m_DataModuleIDs.find(moduleName);
	    if (itr != m_DataModuleIDs.end())
	        return (*itr).second;
	*/
	return -1;
}

std::string PresetMan::GetModuleNameFromPath(const std::string& dataPath) const {
	if (dataPath.empty()) {
		return "";
	}
	size_t slashPos = dataPath.find_first_of("/\\");

	// Include trailing slash in the substring range in case we need to match against the Data/Mods/Userdata directory.
	std::string moduleName = (slashPos != std::string::npos) ? dataPath.substr(0, slashPos + 1) : dataPath;

	// Check if path starts with Data/ or the Mods/Userdata dir names and remove that part to get to the actual module name.
	if (moduleName == System::GetDataDirectory() || moduleName == System::GetModDirectory() || moduleName == System::GetUserdataDirectory()) {
		std::string shortenPath = dataPath.substr(slashPos + 1);
		slashPos = shortenPath.find_first_of("/\\");
		moduleName = shortenPath.substr(0, slashPos + 1);
	}

	if (!moduleName.empty() && moduleName.back() == '/') {
		moduleName.pop_back();
	}
	return moduleName;
}

int PresetMan::GetModuleIDFromPath(const std::string& dataPath) {
	if (dataPath.empty()) {
		return -1;
	}
	return GetModuleID(GetModuleNameFromPath(dataPath));
}

bool PresetMan::IsModuleOfficial(const std::string& moduleName) const {
	return std::find(c_OfficialModules.begin(), c_OfficialModules.end(), moduleName) != c_OfficialModules.end();
}

bool PresetMan::IsModuleUserdata(const std::string& moduleName) const {
	auto userdataModuleItr = std::find_if(c_UserdataModules.begin(), c_UserdataModules.end(),
	                                      [&moduleName](const auto& userdataModulesEntry) {
		                                      return userdataModulesEntry.first == moduleName;
	                                      });
	return userdataModuleItr != c_UserdataModules.end();
}

std::string PresetMan::GetFullModulePath(const std::string& modulePath) const {
	// Note: Mods may use mixed path separators, which aren't supported on non Windows systems.
	// Since Windows supports both forward and backslash separators it's safe to replace all backslashes with forward slashes.
	std::string modulePathGeneric = std::filesystem::path(modulePath).generic_string();
	std::replace(modulePathGeneric.begin(), modulePathGeneric.end(), '\\', '/');

	const std::string pathTopDir = modulePathGeneric.substr(0, modulePathGeneric.find_first_of("/") + 1);
	const std::string moduleName = GetModuleNameFromPath(modulePathGeneric);

	std::string moduleTopDir = System::GetModDirectory();

	if (IsModuleOfficial(moduleName)) {
		moduleTopDir = System::GetDataDirectory();
	} else if (IsModuleUserdata(moduleName)) {
		moduleTopDir = System::GetUserdataDirectory();
	}
	return (pathTopDir == moduleTopDir) ? modulePathGeneric : moduleTopDir + modulePathGeneric;
}

bool PresetMan::AddEntityPreset(Entity* pEntToAdd, int whichModule, bool overwriteSame, std::string readFromFile) {
	RTEAssert(whichModule >= 0 && whichModule < (int)m_pDataModules.size(), "Tried to access an out of bounds data module number!");

	return m_pDataModules[whichModule]->AddEntityPreset(pEntToAdd, overwriteSame, readFromFile);
}

const Entity* PresetMan::GetEntityPreset(std::string type, std::string preset, int whichModule) {
	RTEAssert(whichModule < (int)m_pDataModules.size(), "Tried to access an out of bounds data module number!");

	const Entity* pRetEntity = 0;

	// Preset name might have "[ModuleName]/" preceding it, detect it here and select proper module!
	int slashPos = preset.find_first_of('/');
	if (slashPos != std::string::npos) {
		// Get the module ID and cut off the module specifier in the string
		whichModule = GetModuleID(preset.substr(0, slashPos));
		preset = preset.substr(slashPos + 1);
	}

	// All modules
	if (whichModule < 0) {
		// Search all modules
		for (int i = 0; i < m_pDataModules.size() && !pRetEntity; ++i)
			pRetEntity = m_pDataModules[i]->GetEntityPreset(type, preset);
	}
	// Specific module
	else {
		// Try to get it from the asked for module
		pRetEntity = m_pDataModules[whichModule]->GetEntityPreset(type, preset);

		// If couldn't find it in there, then try all the official modules!
		if (!pRetEntity) {
			RTEAssert(m_OfficialModuleCount <= m_pDataModules.size(), "More official modules than modules loaded?!");
			for (int i = 0; i < m_OfficialModuleCount && !pRetEntity; ++i) {
				pRetEntity = m_pDataModules[i]->GetEntityPreset(type, preset);
			}
		}
	}

	return pRetEntity;
}

const Entity* PresetMan::GetEntityPreset(Reader& reader) {
	// The reader is aware of which DataModule it is reading within
	int whichModule = reader.GetReadModuleID();
	RTEAssert(whichModule >= 0 && whichModule < (int)m_pDataModules.size(), "Reader has an out of bounds module number!");

	std::string ClassName;
	const Entity::ClassInfo* pClass = 0;
	Entity* pNewInstance = 0;
	const Entity* pReturnPreset = 0;
	// Load class name and then preset instance
	reader >> ClassName;
	pClass = Entity::ClassInfo::GetClass(ClassName);

	if (pClass && pClass->IsConcrete()) {
		// Instantiate
		pNewInstance = pClass->NewInstance();

		// Get this before reading entity, since if it's the last one in its datafile, the stream will show the parent file instead
		std::string entityFilePath = reader.GetCurrentFilePath();

		bool presetTookOwnership = false;

		// Try to read in the preset instance's data from the reader
		if (pNewInstance && pNewInstance->Create(reader, false) < 0) {
			// Abort loading if we can't create entity and it's not in a module that allows ignoring missing items.
			if (!g_PresetMan.GetDataModule(whichModule)->GetIgnoreMissingItems())
				RTEAbort("Reading of a preset instance \"" + pNewInstance->GetPresetName() + "\" of class " + pNewInstance->GetClassName() + " failed in file " + reader.GetCurrentFilePath() + ", shortly before line #" + reader.GetCurrentFileLine());
		} else if (pNewInstance) {
			// Try to add the instance to the collection. The read-in instance isn't used after this, so let the module keep it directly instead of making a copy of it.
			m_pDataModules[whichModule]->AddEntityPreset(pNewInstance, reader.GetPresetOverwriting(), entityFilePath, &presetTookOwnership);

			// Regardless of whether there was a collision or not, use whatever now exists in the instance map of that class and name
			pReturnPreset = m_pDataModules[whichModule]->GetEntityPreset(pNewInstance->GetClassName(), pNewInstance->GetPresetName());
			// If the instance wasn't found in the specific DataModule, try to find it in all the official ones instead
			if (!pReturnPreset) {
				RTEAssert(m_OfficialModuleCount <= m_pDataModules.size(), "More official modules than modules loaded?!");
				for (int i = 0; i < m_OfficialModuleCount && !pReturnPreset; ++i)
					pReturnPreset = m_pDataModules[i]->GetEntityPreset(pNewInstance->GetClassName(), pNewInstance->GetPresetName());
			}
		}
		// Get rid of the read-in instance, unless the module took it as the preset itself. Otherwise its copy is now either added to the map, or discarded as there already was something in there of the same name.
		if (!presetTookOwnership) {
			delete pNewInstance;
		}
		pNewInstance = 0;
	} else
		pReturnPreset = 0;

	return pReturnPreset;
}

Entity* PresetMan::ReadReflectedPreset(Reader& reader) {
	// The reader is aware of which DataModule it's reading within
	int whichModule = reader.GetReadModuleID();
	RTEAssert(whichModule >= 0 && whichModule < (int)m_pDataModules.size(), "Reader has an out of bounds module number!");

	std::string ClassName;
	const Entity::ClassInfo* pClass = 0;
	Entity* pNewInstance = 0;
	// Load class name and then preset instance
	reader >> ClassName;
	pClass = Entity::ClassInfo::GetClass(ClassName);

	if (pClass && pClass->IsConcrete()) {
		// Instantiate
		pNewInstance = pClass->NewInstance();

		// Get this before reading entity, since if it's the last one in its datafile, the stream will show the parent file instead
		std::string entityFilePath = reader.GetCurrentFilePath();

		// Try to read in the preset instance's data from the reader
		if (pNewInstance && pNewInstance->Create(reader, false) < 0) {
			if (!g_PresetMan.GetDataModule(whichModule)->GetIgnoreMissingItems())
				RTEAbort("Reading of a preset instance \"" + pNewInstance->GetPresetName() + "\" of class " + pNewInstance->GetClassName() + " failed in file " + reader.GetCurrentFilePath() + ", shortly before line #" + reader.GetCurrentFileLine());
		} else {
			// Try to add the instance to the collection.
			// Note that we'll return this instance regardless of whether the adding was succesful or not
			m_pDataModules[whichModule]->AddEntityPreset(pNewInstance, reader.GetPresetOverwriting(), entityFilePath);
			return pNewInstance;
		}
	}

	return 0;
}

bool PresetMan::GetAllOfType(std::list<Entity*>& entityList, std::string type, int whichModule) {
	if (type.empty())
		return false;

	bool foundAny = false;

	// All modules
	if (whichModule < 0) {
		// Send the list to each module
		for (int i = 0; i < m_pDataModules.size(); ++i)
			foundAny = m_pDataModules[i]->GetAllOfType(entityList, type) || foundAny;
	}
	// Specific module
	else {
		RTEAssert(whichModule < (int)m_pDataModules.size(), "Trying to get from an out of bounds DataModule ID!");
		foundAny = m_pDataModules[whichModule]->GetAllOfType(entityList, type);
	}

	return foundAny;
}

bool PresetMan::GetAllOfTypeInModuleSpace(std::list<Entity*>& entityList, std::string type, int whichModuleSpace) {
	if (type.empty())
		return false;

	bool foundAny = false;

	// All modules
	if (whichModuleSpace < 0)
		foundAny = GetAllOfType(entityList, type, whichModuleSpace);
	// Specific module space
	else {
		// Get all entitys of the specific type in the official modules loaded before the specified one
		for (int module = 0; module < m_OfficialModuleCount && module < whichModuleSpace; ++module)
			foundAny = GetAllOfType(entityList, type, module) || foundAny;

		// Now get the groups of the specified module (official or not)
		foundAny = GetAllOfType(entityList, type, whichModuleSpace) || foundAny;
	}

	return foundAny;
}

bool PresetMan::GetAllOfGroups(std::list<Entity*>& entityList, const std::vector<std::string>& groups, const std::string& type, int whichModule) {
	RTEAssert(!groups.empty(), "Looking for empty groups in PresetMan::GetAllOfGroups!");
	bool foundAny = false;

	if (whichModule < 0) {
		for (DataModule* dataModule: m_pDataModules) {
			foundAny = dataModule->GetAllOfGroups(entityList, groups, type) || foundAny;
		}
	} else {
		RTEAssert(whichModule < (int)m_pDataModules.size(), "Trying to get from an out of bounds DataModule ID in PresetMan::GetAllOfGroups!");
		foundAny = m_pDataModules[whichModule]->GetAllOfGroups(entityList, groups, type);
	}
	return foundAny;
}

bool PresetMan::GetAllNotOfGroups(std::list<Entity*>& entityList, const std::vector<std::string>& groups, const std::string& type, int whichModule) {
	if (groups.empty()) {
		RTEAbort("Looking for empty groups in PresetMan::GetAllNotOfGroups!");
	} else if (std::find(groups.begin(), groups.end(), "All") != groups.end()) {
		RTEAbort("Trying to exclude all groups while looking for presets in PresetMan::GetAllNotOfGroups!");
	}

	bool foundAny = false;

	if (whichModule < 0) {
		for (DataModule* dataModule: m_pDataModules) {
			foundAny = dataModule->GetAllNotOfGroups(entityList, groups, type) || foundAny;
		}
	} else {
		RTEAssert(whichModule < (int)m_pDataModules.size(), "Trying to get from an out of bounds DataModule ID in PresetMan::GetAllNotOfGroups!");
		foundAny = m_pDataModules[whichModule]->GetAllNotOfGroups(entityList, groups, type);
	}
	return foundAny;
}

Entity* PresetMan::GetRandomOfGroup(std::string group, std::string type, int whichModule) {
	RTEAssert(!group.empty(), "Looking for empty group!");

	bool foundAny = false;
	// The total list we'll select a random one from
	std::list<Entity*> entityList;

	// All modules
	if (whichModule < 0) {
		// Get from all modules
		for (int i = 0; i < m_pDataModules.size(); ++i)
			// Send the list to each module, let them add
			foundAny = m_pDataModules[i]->GetAllOfGroups(entityList, {group}, type) || foundAny;
	}
	// Specific one
	else {
		RTEAssert(whichModule < m_pDataModules.size(), "Trying to get from an out of bounds DataModule ID!");
		foundAny = m_pDataModules[whichModule]->GetAllOfGroups(entityList, {group}, type);
	}

	// Didn't find any of that group in those module(s)
	if (!foundAny)
		return 0;

	// Pick one and return it
	int current = 0;
	int selection = RandomNum<int>(0, entityList.size() - 1);
	for (std::list<Entity*>::iterator itr = entityList.begin(); itr != entityList.end(); ++itr) {
		if (current == selection)
			return (*itr);
		current++;
	}

	RTEAssert(0, "Tried selecting randomly but didn't?");
	return 0;
}

Entity* PresetMan::GetRandomBuyableOfGroupFromTech(std::string group, std::string type, int whichModule) {
	RTEAssert(!group.empty(), "Looking for empty group!");

	bool foundAny = false;
	// The total list we'll select a random one from
	std::list<Entity*> entityList;
	std::list<Entity*> tempList;

	// All modules
	if (whichModule < 0) {
		for (DataModule* dataModule: m_pDataModules) {
			if (dataModule->IsFaction()) {
				foundAny = dataModule->GetAllOfGroups(tempList, {group}, type) || foundAny;
			}
		}
	} else {
		RTEAssert(whichModule < m_pDataModules.size(), "Trying to get from an out of bounds DataModule ID!");
		foundAny = m_pDataModules[whichModule]->GetAllOfGroups(tempList, {group}, type);
	}

	// Filter found entities, we need only buyables
	if (foundAny) {
		// Do not filter anything if we're looking for brains
		if (group == "Brains") {
			foundAny = false;
			for (std::list<Entity*>::iterator oItr = tempList.begin(); oItr != tempList.end(); ++oItr) {
				entityList.push_back(*oItr);
				foundAny = true;
			}
		} else {
			foundAny = false;
			for (std::list<Entity*>::iterator oItr = tempList.begin(); oItr != tempList.end(); ++oItr) {
				SceneObject* pSObject = dynamic_cast<SceneObject*>(*oItr);
				// Buyable and not brain?
				if (pSObject && pSObject->IsBuyable() && !pSObject->IsBuyableInObjectPickerOnly() && !pSObject->IsInGroup("Brains")) {
					entityList.push_back(*oItr);
					foundAny = true;
				}
			}
		}
	}

	// Didn't find any of that group in those module(s)
	if (!foundAny)
		return 0;

	// Pick one and return it
	int current = 0;
	int selection = RandomNum<int>(0, entityList.size() - 1);

	int totalWeight = 0;
	for (std::list<Entity*>::iterator itr = entityList.begin(); itr != entityList.end(); ++itr)
		totalWeight += (*itr)->GetRandomWeight();

	// Use random weights if looking in specific modules
	if (whichModule >= 0) {
		if (totalWeight == 0)
			return 0;

		selection = RandomNum(0, totalWeight - 1);

		for (std::list<Entity*>::iterator itr = entityList.begin(); itr != entityList.end(); ++itr) {
			bool found = false;
			int bucketCounter = 0;

			if ((*itr)->GetRandomWeight() > 0) {
				while (bucketCounter < (*itr)->GetRandomWeight()) {
					if (current == selection) {
						found = true;
						break;
					}

					current++;
					bucketCounter++;
				}
			}

			if (found)
				return (*itr);
		}
	} else {
		for (std::list<Entity*>::iterator itr = entityList.begin(); itr != entityList.end(); ++itr) {
			if (current == selection)
				return (*itr);

			current++;
		}
	}

	RTEAssert(0, "Tried selecting randomly but didn't?");
	return 0;
}

bool PresetMan::GetAllOfGroupInModuleSpace(std::list<Entity*>& entityList, std::string group, std::string type, int whichModuleSpace) {
	RTEAssert(!group.empty(), "Looking for empty group!");

	bool foundAny = false;

	// All modules
	if (whichModuleSpace < 0)
		foundAny = GetAllOfGroup(entityList, group, type, whichModuleSpace);
	// Specific module space
	else {
		// Get all entitys of the specific group the official modules loaded before the specified one
		for (int module = 0; module < m_OfficialModuleCount && module < whichModuleSpace; ++module)
			foundAny = GetAllOfGroup(entityList, group, type, module) || foundAny;

		// Now get the groups of the specified module (official or not)
		foundAny = GetAllOfGroup(entityList, group, type, whichModuleSpace) || foundAny;
	}

	return foundAny;
}

Entity* PresetMan::GetRandomOfGroupInModuleSpace(std::string group, std::string type, int whichModuleSpace) {
	RTEAssert(!group.empty(), "Looking for empty group!");

	bool foundAny = false;
	// The total list we'll select a random one from
	std::list<Entity*> entityList;

	// All modules
	if (whichModuleSpace < 0)
		foundAny = GetAllOfGroup(entityList, group, type, whichModuleSpace);
	// Specific module space
	else {
		// Get all entitys of the specific group the official modules loaded before the specified one
		for (int module = 0; module < m_OfficialModuleCount && module < whichModuleSpace; ++module)
			foundAny = GetAllOfGroup(entityList, group, type, module) || foundAny;

		// Now get the groups of the specified module (official or not)
		foundAny = GetAllOfGroup(entityList, group, type, whichModuleSpace) || foundAny;
	}

	// Didn't find any of that group in those module(s)
	if (!foundAny)
		return 0;

	// Pick one and return it
	int current = 0;
	int selection = RandomNum<int>(0, entityList.size() - 1);
	for (std::list<Entity*>::iterator itr = entityList.begin(); itr != entityList.end(); ++itr) {
		if (current == selection)
			return (*itr);
		current++;
	}

	RTEAssert(0, "Tried selecting randomly but didn't?");
	return 0;
}

std::string PresetMan::GetEntityDataLocation(std::string type, std::string preset, int whichModule) {
	RTEAssert(whichModule < (int)m_pDataModules.size(), "Tried to access an out of bounds data module number!");

	std::string pRetPath = "";

	// All modules
	if (whichModule < 0) {
		// Search all modules
		for (int i = 0; i < m_pDataModules.size() && pRetPath.empty(); ++i)
			pRetPath = m_pDataModules[i]->GetEntityDataLocation(type, preset);
	}
	// Specific module
	else {
		// Try to get it from the asked for module
		pRetPath = m_pDataModules[whichModule]->GetEntityDataLocation(type, preset);

		// If couldn't find it in there, then try all the official modules!
		if (pRetPath.empty()) {
			RTEAssert(m_OfficialModuleCount <= m_pDataModules.size(), "More official modules than modules loaded?!");
			for (int i = 0; i < m_OfficialModuleCount && pRetPath.empty(); ++i) {
				pRetPath = m_pDataModules[i]->GetEntityDataLocation(type, preset);
			}
		}
	}

	return pRetPath;
}

void PresetMan::ReloadAllScripts() const {
	g_LuaMan.ClearUserModuleCache();
	for (const DataModule* dataModule: m_pDataModules) {
		dataModule->ReloadAllScripts();
	}
	g_MovableMan.ReloadLuaScripts();
	g_ConsoleMan.PrintString("SYSTEM: Scripts reloaded!");
}

bool PresetMan::ReloadEntityPreset(const std::string& presetName, const std::string& className, const std::string& moduleName, bool storeReloadedPresetDataForQuickReloading) {
	if (className.empty() || presetName.empty()) {
		g_ConsoleMan.PrintString("ERROR: Trying to reload Entity preset without specifying preset name or type!");
		return false;
	}

	int moduleId = -1;
	if (moduleName != "") {
		moduleId = GetModuleID(moduleName);
		if (moduleId < 0) {
			g_ConsoleMan.PrintString("ERROR: Failed to find data module with name \"" + moduleName + "\" while attempting to reload an Entity preset with name \"" + presetName + "\" of type \"" + className + "\"!");
			return false;
		}
	}
	std::string actualDataModuleOfPreset = moduleName;

	std::string presetDataLocation = GetEntityDataLocation(className, presetName, moduleId);
	if (presetDataLocation.empty()) {
		g_ConsoleMan.PrintString("ERROR: Failed to locate data of Entity preset with name \"" + presetName + "\" of type \"" + className + "\" in \"" + moduleName + "\" or any official module! The preset might not exist!");
		return false;
	}

	// GetEntityDataLocation will attempt to locate the preset in the official modules if it fails to locate it in the specified module. Warn and correct the result string.
	if (std::string presetDataLocationModuleName = presetDataLocation.substr(0, presetDataLocation.find_first_of("/\\")); presetDataLocationModuleName != actualDataModuleOfPreset) {
		actualDataModuleOfPreset = presetDataLocationModuleName;
		if (moduleName != "") {
			g_ConsoleMan.PrintString("WARNING: Failed to locate data of Entity preset with name \"" + presetName + "\" of type \"" + className + "\" in \"" + moduleName + "\"! Entity preset data matching the name and type was found in \"" + actualDataModuleOfPreset + "\"!");
		}
	}

	m_ReloadEntityPresetCalledThisUpdate = true;

	Reader reader(presetDataLocation.c_str(), true);
	while (reader.NextProperty()) {
		reader.ReadPropName();
		g_PresetMan.GetEntityPreset(reader);
	}
	g_ConsoleMan.PrintString("SYSTEM: Entity preset with name \"" + presetName + "\" of type \"" + className + "\" defined in \"" + actualDataModuleOfPreset + "\" was successfully reloaded");

	if (storeReloadedPresetDataForQuickReloading) {
		m_LastReloadedEntityPresetInfo[0] = presetName;
		m_LastReloadedEntityPresetInfo[1] = className;
		m_LastReloadedEntityPresetInfo[2] = moduleName == "" ? actualDataModuleOfPreset : moduleName; // If there was a module name, store it as-is so that if there's a data location warning, it persists on every quick reload.
	}
	return true;
}

bool PresetMan::QuickReloadEntityPreset() {
	for (const std::string& entityPresetInfoEntry: m_LastReloadedEntityPresetInfo) {
		if (entityPresetInfoEntry.empty()) {
			g_ConsoleMan.PrintString("ERROR: Trying to quick reload Entity preset when there is nothing set to reload!");
			return false;
		}
	}
	return ReloadEntityPreset(m_LastReloadedEntityPresetInfo[0], m_LastReloadedEntityPresetInfo[1], m_LastReloadedEntityPresetInfo[2]);
}

bool PresetMan::AddMaterialMapping(int fromID, int toID, int whichModule) {
	RTEAssert(whichModule >= m_OfficialModuleCount && whichModule < m_pDataModules.size(), "Tried to make a material mapping in an offical or out-of-bounds DataModule!");

	return m_pDataModules[whichModule]->AddMaterialMapping(fromID, toID);
}

void PresetMan::RegisterGroup(std::string newGroup, int whichModule) {
	RTEAssert(whichModule >= 0 && whichModule < (int)m_pDataModules.size(), "Tried to access an out of bounds data module number!");

	// Register in the handy total list
	m_TotalGroupRegister.push_back(newGroup);
	m_TotalGroupRegister.sort();
	m_TotalGroupRegister.unique();

	// Register in the specified module too
	m_pDataModules[whichModule]->RegisterGroup(newGroup);
}

bool PresetMan::GetGroups(std::list<std::string>& groupList, int whichModule, std::string withType) const {
	RTEAssert(whichModule < (int)m_pDataModules.size(), "Tried to access an out of bounds data module number!");

	bool foundAny = false;

	// Asked for ALL groups ever registered
	if (whichModule < 0) {
		// Get all applicable groups
		if (withType == "All" || withType.empty()) {
			for (std::list<std::string>::const_iterator gItr = m_TotalGroupRegister.begin(); gItr != m_TotalGroupRegister.end(); ++gItr)
				groupList.push_back(*gItr);

			foundAny = !m_TotalGroupRegister.empty();
		}
		// Filter out groups without any entitys of the specified type
		else {
			for (int module = 0; module < (int)m_pDataModules.size(); ++module)
				foundAny = m_pDataModules[module]->GetGroupsWithType(groupList, withType) || foundAny;
		}
	}
	// Asked for specific DataModule's groups
	else if (!m_pDataModules[whichModule]->GetGroupRegister()->empty()) {
		// Get ALL groups of that module
		if (withType == "All" || withType.empty()) {
			const std::list<std::string>* pGroupList = m_pDataModules[whichModule]->GetGroupRegister();
			for (std::list<std::string>::const_iterator gItr = pGroupList->begin(); gItr != pGroupList->end(); ++gItr)
				groupList.push_back(*gItr);

			foundAny = !pGroupList->empty();
		}
		// Get only modules that contain an entity of valid type
		else
			foundAny = m_pDataModules[whichModule]->GetGroupsWithType(groupList, withType) || foundAny;
	}

	return foundAny;
}

bool PresetMan::GetModuleSpaceGroups(std::list<std::string>& groupList, int whichModule, std::string withType) const {
	RTEAssert(whichModule < (int)m_pDataModules.size(), "Tried to access an out of bounds data module number!");

	bool foundAny = false;

	// If all, then just copy the total register
	if (whichModule < 0) {
		// Just get all groups ever registered
		if (withType == "All" || withType.empty()) {
			for (std::list<std::string>::const_iterator gItr = m_TotalGroupRegister.begin(); gItr != m_TotalGroupRegister.end(); ++gItr)
				groupList.push_back(*gItr);

			foundAny = !m_TotalGroupRegister.empty();
		}
		// Get type filtered groups from ALL data modules
		else {
			for (int module = 0; module < (int)m_pDataModules.size(); ++module)
				foundAny = GetGroups(groupList, module, withType) || foundAny;
		}
	}
	// Getting modulespace of specific module
	else {
		// Get all groups of the official modules that are loaded before the specified one
		for (int module = 0; module < m_OfficialModuleCount && module < whichModule; ++module)
			foundAny = GetGroups(groupList, module, withType) || foundAny;

		// Now get the groups of the specified module (official or not)
		foundAny = GetGroups(groupList, whichModule, withType) || foundAny;

		// Make sure there are no dupe groups in the list
		groupList.sort();
		groupList.unique();
	}

	return foundAny;
}

Actor* PresetMan::GetLoadout(std::string loadoutName, std::string module, bool spawnDropShip) {
	return GetLoadout(loadoutName, GetModuleID(module), spawnDropShip);
}

Actor* PresetMan::GetLoadout(std::string loadoutName, int moduleNumber, bool spawnDropShip) {
	if (spawnDropShip) {
		// Find the Loadout that this Deployment is referring to
		const Loadout* pLoadout = dynamic_cast<const Loadout*>(g_PresetMan.GetEntityPreset("Loadout", loadoutName, moduleNumber));
		if (pLoadout) {
			const ACraft* pCraftPreset = pLoadout->GetDeliveryCraft();
			if (pCraftPreset) {
				ACraft* pCraft = dynamic_cast<ACraft*>(pCraftPreset->Clone());
				if (pCraft) {
					float tally = 0;
					// Create and pass along the first Actor and his inventory defined in the Loadout
					Actor* pActor = pLoadout->CreateFirstActor(moduleNumber, 1, 1, tally);
					// Set the position and team etc for the Actor we are prepping to spawn
					if (pActor)
						pCraft->AddInventoryItem(pActor);
				}
				return pCraft;
			}
		}
	} else {
		// Find the Loadout that this Deployment is referring to
		const Loadout* pLoadout = dynamic_cast<const Loadout*>(g_PresetMan.GetEntityPreset("Loadout", loadoutName, moduleNumber));
		if (pLoadout) {
			float tally = 0;
			// Create and pass along the first Actor and his inventory defined in the Loadout
			Actor* pReturnActor = pLoadout->CreateFirstActor(moduleNumber, 1, 1, tally);
			// Set the position and team etc for the Actor we are prepping to spawn
			return pReturnActor;
		}
	}

	return 0;
}

void PresetMan::FindAndExtractZippedModules() const {
	LoadingProfiler::ScopedTimer profilerTimer(LoadingProfiler::Section::ZipExtraction);
	// Gather the zipped modules up front so the total number of them is known for the overall progress report.
	std::vector<std::filesystem::path> zippedModulePaths;
	for (const std::filesystem::directory_entry& directoryEntry: std::filesystem::directory_iterator(System::GetWorkingDirectory() + System::GetModDirectory())) {
		if (directoryEntry.path().generic_string().ends_with(System::GetZippedModulePackageExtension())) {
			zippedModulePaths.emplace_back(directoryEntry.path());
		}
	}

	for (size_t i = 0; i < zippedModulePaths.size(); ++i) {
		LoadingScreen::LoadingSplashOverallProgressReport("Extracting Mod ZIP " + std::to_string(i + 1) + " of " + std::to_string(zippedModulePaths.size()), i == 0);
		LoadingScreen::LoadingSplashProgressReport("Extracting Data Module from: " + zippedModulePaths[i].filename().generic_string(), true);
		LoadingScreen::LoadingSplashProgressReport(System::ExtractZippedDataModule(zippedModulePaths[i].generic_string()), true);
	}
}
