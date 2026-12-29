#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

namespace RTE {

	/// Lightweight profiler for diagnosing module loading performance.
	/// Time is accumulated per section exclusively, meaning time spent in nested sections is subtracted from the enclosing section, so all sections add up to the total profiled time.
	/// Only the thread that enabled profiling is profiled, so sections hit from other threads (e.g. threaded Lua states during gameplay) are ignored.
	class LoadingProfiler {

	public:
		/// The profiled sections of module loading.
		enum class Section : uint8_t {
			Other,
			IniParsing,
			IniFileOpening,
			ImageFileReading,
			PngDecoding,
			BmpLoading,
			ImageAlphaChannel,
			SoundLoading,
			LuaScriptSetup,
			LuaFileReading,
			LuaCompiling,
			LuaExecution,
			PresetRegistration,
			PresetCloning,
			PresetLookup,
			AtomGroupGeneration,
			PathChecks,
			ProgressReport,
			ZipExtraction,
			Count
		};

		static constexpr size_t c_SectionCount = static_cast<size_t>(Section::Count);

		/// Accumulated exclusive time and number of entries per section.
		struct Totals {
			std::array<std::chrono::steady_clock::duration, c_SectionCount> Time{};
			std::array<uint64_t, c_SectionCount> Calls{};
		};

		/// Times a section for the lifetime of this object. Does nothing if profiling is disabled or this isn't the profiled thread.
		/// Also does nothing if the enclosing section is the same section, so recursive or nested calls of the same section are counted as one entry of the outermost one.
		class ScopedTimer {

		public:
			explicit ScopedTimer(Section section) {
				if (s_Enabled.load(std::memory_order_relaxed) && s_StackDepth < c_MaxStackDepth && (s_StackDepth == 0 || s_Stack[s_StackDepth - 1].ActiveSection != section) && std::this_thread::get_id() == s_ProfiledThread) {
					m_Active = true;
					s_Stack[s_StackDepth++] = {section, std::chrono::steady_clock::now(), std::chrono::steady_clock::duration::zero()};
				}
			}

			~ScopedTimer() {
				if (m_Active) {
					EndSection();
				}
			}

			ScopedTimer(const ScopedTimer& reference) = delete;
			ScopedTimer& operator=(const ScopedTimer& rhs) = delete;

		private:
			bool m_Active = false; //!< Whether this timer pushed a section onto the stack and needs to pop it.
		};

		/// Enables profiling on the calling thread. Must not be called while any ScopedTimer is active.
		static void Enable() {
			s_ProfiledThread = std::this_thread::get_id();
			s_StackDepth = 0;
			s_Enabled.store(true, std::memory_order_relaxed);
		}

		/// Disables profiling. Accumulated totals are kept.
		static void Disable() { s_Enabled.store(false, std::memory_order_relaxed); }

		/// Gets the accumulated totals of all sections.
		/// @return The accumulated Totals.
		static const Totals& GetTotals() { return s_Totals; }

		/// Records a run of a Lua script file, so the number of runs can be compared to the number of unique scripts. Does nothing if profiling is disabled or this isn't the profiled thread.
		/// @param scriptPath The path of the script file that was run.
		static void RecordLuaScriptRun(const std::string& scriptPath) {
			if (s_Enabled.load(std::memory_order_relaxed) && std::this_thread::get_id() == s_ProfiledThread) {
				s_LuaScriptRunCounts[scriptPath]++;
			}
		}

		/// Gets how many times each Lua script file was run while profiling.
		/// @return Map of script file paths to the number of times they were run.
		static const std::unordered_map<std::string, uint32_t>& GetLuaScriptRunCounts() { return s_LuaScriptRunCounts; }

		/// Gets the human readable name of a section.
		/// @param section The section to get the name of.
		/// @return The name of the section.
		static std::string_view GetSectionName(Section section) {
			switch (section) {
				case Section::Other: return "Other";
				case Section::IniParsing: return "INI parsing";
				case Section::IniFileOpening: return "INI file reading";
				case Section::ImageFileReading: return "Image file reading";
				case Section::PngDecoding: return "PNG decoding";
				case Section::BmpLoading: return "BMP loading";
				case Section::ImageAlphaChannel: return "Image alpha channel";
				case Section::SoundLoading: return "Sound loading";
				case Section::LuaScriptSetup: return "Lua script setup";
				case Section::LuaFileReading: return "Lua file reading";
				case Section::LuaCompiling: return "Lua compiling";
				case Section::LuaExecution: return "Lua execution";
				case Section::PresetRegistration: return "Preset registration";
				case Section::PresetCloning: return "Preset cloning";
				case Section::PresetLookup: return "Preset lookup";
				case Section::AtomGroupGeneration: return "Atom group generation";
				case Section::PathChecks: return "Path checks";
				case Section::ProgressReport: return "Progress report & logging";
				case Section::ZipExtraction: return "Zip extraction";
				default: return "Unknown";
			}
		}

	private:
		/// A section currently being timed.
		struct StackFrame {
			Section ActiveSection; //!< The section being timed.
			std::chrono::steady_clock::time_point StartTime; //!< When the section was entered.
			std::chrono::steady_clock::duration ChildTime; //!< Total time spent in sections nested in this one, to be subtracted from its own time.
		};

		static constexpr int c_MaxStackDepth = 256; //!< Maximum nesting depth of timed sections. Deeper sections aren't timed and their time goes to the enclosing section.

		inline static std::atomic<bool> s_Enabled = false; //!< Whether profiling is enabled.
		inline static std::thread::id s_ProfiledThread; //!< The thread being profiled.
		inline static Totals s_Totals; //!< The accumulated totals of all sections.
		inline static std::array<StackFrame, c_MaxStackDepth> s_Stack; //!< The stack of sections currently being timed.
		inline static int s_StackDepth = 0; //!< The number of sections currently being timed.
		inline static std::unordered_map<std::string, uint32_t> s_LuaScriptRunCounts; //!< How many times each Lua script file was run while profiling.

		/// Pops the innermost section, adding its exclusive time to the totals and its full time to the enclosing section's child time.
		static void EndSection() {
			const StackFrame& frame = s_Stack[--s_StackDepth];
			const std::chrono::steady_clock::duration elapsedTime = std::chrono::steady_clock::now() - frame.StartTime;
			const size_t sectionIndex = static_cast<size_t>(frame.ActiveSection);

			s_Totals.Time[sectionIndex] += elapsedTime - frame.ChildTime;
			s_Totals.Calls[sectionIndex]++;
			if (s_StackDepth > 0) {
				s_Stack[s_StackDepth - 1].ChildTime += elapsedTime;
			}
		}
	};
} // namespace RTE
