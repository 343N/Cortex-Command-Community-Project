#include "LoadingScreen.h"

#include "WindowMan.h"
#include "FrameMan.h"
#include "SceneLayer.h"
#include "Writer.h"

#include "GUI.h"
#include "AllegroScreen.h"
#include "AllegroBitmap.h"
#include "GUIInputWrapper.h"
#include "GUICollectionBox.h"
#include "GUIListBox.h"
#include "System.h"
#include "LoadingProfiler.h"

#include <array>
#include <chrono>
#include <ctime>

using namespace RTE;

void LoadingScreen::Clear() {
	m_LoadingLogWriter = nullptr;
	m_LoadingTimesLogWriter = nullptr;
	m_LoadingSplashBitmap = nullptr;
	m_ProgressListboxBitmap = nullptr;
	m_ProgressListboxPosX = 0;
	m_ProgressListboxPosY = 0;
	m_ProgressReportDisabled = false;
}

void LoadingScreen::Create(AllegroScreen* guiScreen, GUIInputWrapper* guiInput, bool progressReportDisabled) {
	GUIControlManager loadingScreenManager;
	RTEAssert(loadingScreenManager.Create(guiScreen, guiInput, "Base.rte/GUIs/Skins/Menus", "LoadingScreenSkin.ini"), "Failed to create GUI Control Manager and load it from Base.rte/GUIs/Skins/Menus/LoadingScreenSkin.ini");
	loadingScreenManager.Load("Base.rte/GUIs/LoadingGUI.ini");

	m_ProgressReportDisabled = progressReportDisabled;

	g_WindowMan.ClearRenderer();

	// The progress box is always shown. With the detailed progress report disabled it only displays the overall module extraction and loading progress.
	CreateProgressReportListbox(&loadingScreenManager);
	CreateLoadingSplash(m_ProgressListboxPosX / 4);
	DrawLoadingSplash();

	draw_sprite(g_FrameMan.GetBackBuffer32(), m_ProgressListboxBitmap, m_ProgressListboxPosX, m_ProgressListboxPosY);

	// Now recreate the loading splash without the offset. This one will be reused in Activity restarting.
	CreateLoadingSplash();

	g_WindowMan.UploadFrame();

	if (!m_LoadingLogWriter) {
		m_LoadingLogWriter = std::make_unique<Writer>("LogLoading.txt");
		if (!m_LoadingLogWriter->WriterOK()) {
			RTEError::ShowMessageBox("Failed to instantiate the Loading Log writer!\nModule loading will proceed without being logged!");
			m_LoadingLogWriter.reset();
		}
	}
	if (!m_LoadingTimesLogWriter) {
		// Timestamp the file name so previous logs aren't overwritten. The year-to-seconds order keeps the files sorted chronologically when sorted alphabetically.
		const time_t currentTime = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
		std::array<char, 32> formattedTimestamp = {};
		std::strftime(formattedTimestamp.data(), formattedTimestamp.size(), "%Y-%m-%d_%H-%M-%S", std::localtime(&currentTime));
		m_LoadingTimesLogWriter = std::make_unique<Writer>("LogLoadingTimes_" + std::string(formattedTimestamp.data()) + ".txt");
		if (!m_LoadingTimesLogWriter->WriterOK()) {
			RTEError::ShowMessageBox("Failed to instantiate the Loading Times Log writer!\nModule loading times will not be logged!");
			m_LoadingTimesLogWriter.reset();
		}
	}
}

void LoadingScreen::CreateLoadingSplash(int xOffset) {
	if (m_LoadingSplashBitmap) {
		destroy_bitmap(m_LoadingSplashBitmap);
		m_LoadingSplashBitmap = nullptr;
	}
	const BITMAP* backbuffer = g_FrameMan.GetBackBuffer32();

	m_LoadingSplashBitmap = create_bitmap_ex(FrameMan::c_BPP, backbuffer->w, backbuffer->h);
	clear_bitmap(m_LoadingSplashBitmap);

	SceneLayer loadingSplash;
	loadingSplash.Create(ContentFile("Base.rte/GUIs/Title/LoadingSplash.png").GetAsBitmap(COLORCONV_NONE, false), false, Vector(), true, false, Vector(1.0F, 0));
	loadingSplash.SetOffset(Vector(static_cast<float>(((loadingSplash.GetBitmap()->w - g_WindowMan.GetResX()) / 2) + xOffset), 0));

	Box loadingSplashTargetBox(Vector(0, static_cast<float>((g_WindowMan.GetResY() - loadingSplash.GetBitmap()->h) / 2)), static_cast<float>(g_WindowMan.GetResX()), static_cast<float>(loadingSplash.GetBitmap()->h));
	loadingSplash.Draw(m_LoadingSplashBitmap, loadingSplashTargetBox);
}

void LoadingScreen::CreateProgressReportListbox(GUIControlManager* parentControlManager) {
	dynamic_cast<GUICollectionBox*>(parentControlManager->GetControl("root"))->SetSize(g_WindowMan.GetResX(), g_WindowMan.GetResY());
	GUIListBox* listBox = dynamic_cast<GUIListBox*>(parentControlManager->GetControl("ProgressBox"));

	// Make the box a bit bigger if there's room in higher, HD resolutions.
	if (g_WindowMan.GetResX() >= c_DefaultResX) {
		listBox->Resize((g_WindowMan.GetResX() / 3) - 12, listBox->GetHeight());
	}

	listBox->SetPositionRel(g_WindowMan.GetResX() - listBox->GetWidth() - 12, (g_WindowMan.GetResY() / 2) - (listBox->GetHeight() / 2));
	listBox->ClearList();

	if (!m_ProgressListboxBitmap) {
		listBox->SetVisible(false);
		m_ProgressListboxBitmap = create_bitmap_ex(8, listBox->GetWidth(), listBox->GetHeight());
		clear_to_color(m_ProgressListboxBitmap, 54);
		rect(m_ProgressListboxBitmap, 0, 0, listBox->GetWidth() - 1, listBox->GetHeight() - 1, 33);
		rect(m_ProgressListboxBitmap, 1, 1, listBox->GetWidth() - 2, listBox->GetHeight() - 2, 33);
		m_ProgressListboxPosX = listBox->GetXPos();
		m_ProgressListboxPosY = listBox->GetYPos();
	}
}

void LoadingScreen::Destroy() {
	destroy_bitmap(m_LoadingSplashBitmap);
	if (m_ProgressListboxBitmap) {
		destroy_bitmap(m_ProgressListboxBitmap);
	}
	Clear();
}

void LoadingScreen::LoadingSplashProgressReport(const std::string& reportString, bool newItem) {
	LoadingProfiler::ScopedTimer profilerTimer(LoadingProfiler::Section::ProgressReport);
	if (System::IsLoggingToCLI()) {
		System::PrintLoadingToCLI(reportString, newItem);
	}

	// Write out the last line to the log file before starting a new one.
	if (newItem && g_LoadingScreen.m_LoadingLogWriter) {
		g_LoadingScreen.m_LoadingLogWriter->NewLineString(reportString, false);
	}

	if (!g_LoadingScreen.m_ProgressReportDisabled) {
		g_LoadingScreen.DrawProgressReportLine(reportString, newItem);
	}
}

void LoadingScreen::LoadingSplashOverallProgressReport(const std::string& reportString, bool newItem) {
	LoadingProfiler::ScopedTimer profilerTimer(LoadingProfiler::Section::ProgressReport);
	if (g_LoadingScreen.m_ProgressReportDisabled) {
		g_LoadingScreen.DrawProgressReportLine(reportString, newItem);
	}
}

void LoadingScreen::WriteToLoadingLogs(const std::string& logString) {
	if (g_LoadingScreen.m_LoadingLogWriter) {
		g_LoadingScreen.m_LoadingLogWriter->NewLineString(logString, false);
	}
	if (g_LoadingScreen.m_LoadingTimesLogWriter) {
		g_LoadingScreen.m_LoadingTimesLogWriter->NewLineString(logString, false);
		// Flush after every line so the log is complete up to the last loaded module even if loading crashes or hangs.
		g_LoadingScreen.m_LoadingTimesLogWriter->Flush();
	}
}

void LoadingScreen::EndLoadingTimesLog() {
	if (g_LoadingScreen.m_LoadingTimesLogWriter) {
		g_LoadingScreen.m_LoadingTimesLogWriter->EndWrite();
		g_LoadingScreen.m_LoadingTimesLogWriter.reset();
	}
}

void LoadingScreen::DrawProgressReportLine(const std::string& reportString, bool newItem) {
	if (!m_ProgressListboxBitmap) {
		return;
	}
	// Scroll the bitmap upwards to start a new line.
	if (newItem) {
		blit(m_ProgressListboxBitmap, m_ProgressListboxBitmap, 2, 12, 2, 2, m_ProgressListboxBitmap->w - 3, m_ProgressListboxBitmap->h - 12);
	}

	AllegroBitmap drawBitmap(m_ProgressListboxBitmap);

	// Clear current line.
	rectfill(m_ProgressListboxBitmap, 2, m_ProgressListboxBitmap->h - 12, m_ProgressListboxBitmap->w - 3, m_ProgressListboxBitmap->h - 3, 54);
	// Print new line.
	g_FrameMan.GetSmallFont()->DrawAligned(&drawBitmap, 5, m_ProgressListboxBitmap->h - 12, reportString, GUIFont::Left);
	// Lines are drawing over the right edge of the box and we can't cap the width from DrawAligned here so redraw the right edge.
	vline(m_ProgressListboxBitmap, m_ProgressListboxBitmap->w - 2, m_ProgressListboxBitmap->h - 12, m_ProgressListboxBitmap->h - 2, 33);
	vline(m_ProgressListboxBitmap, m_ProgressListboxBitmap->w - 1, m_ProgressListboxBitmap->h - 12, m_ProgressListboxBitmap->h - 2, 33);

	blit(m_ProgressListboxBitmap, g_FrameMan.GetBackBuffer32(), 0, 0, m_ProgressListboxPosX, m_ProgressListboxPosY, m_ProgressListboxBitmap->w, m_ProgressListboxBitmap->h);

	g_WindowMan.ClearRenderer(false);
	g_WindowMan.UploadFrame();
}

void LoadingScreen::DrawLoadingSplash() {
	draw_sprite(g_FrameMan.GetBackBuffer32(), m_LoadingSplashBitmap, 0, 0);
}
