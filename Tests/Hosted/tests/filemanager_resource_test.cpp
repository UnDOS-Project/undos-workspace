#include "sdk_gui_test_support.hpp"

namespace {
INT_PTR CALLBACK winfile_dialog_proc(HWND dialog, UINT message, WPARAM wParam, LPARAM) {
  if (message == WM_INITDIALOG) return TRUE;
  if (message == WM_COMMAND && LOWORD(wParam) == IDCANCEL) {
    SetWindowLongPtr(dialog, DWLP_MSGRESULT, 0);
    return TRUE;
  }
  return FALSE;
}
}

extern "C" const UNDOS_RESOURCE winfile_resources[];
extern "C" const UINT winfile_resources_count;

TEST_CASE("rc2c output for WINFILE res.rc loads through the SDK",
          "[sdk-gui][resource][winfile]") {
  resetBackend();
  backendClientRect = {0, 0, 320, 120};
  backendWindowRect = {0, 0, 322, 142};
  REQUIRE(UndosRegisterResources(winfile_resources, winfile_resources_count));

  char text[128];
  REQUIRE(LoadString(nullptr, 50 /* IDS_COPYDISK */, text, sizeof(text)) > 0);
  REQUIRE(std::string(text) == "Copy Disk");
  HACCEL accel = LoadAccelerators(nullptr, MAKEINTRESOURCE(400 /* WFACCELTABLE */));
  REQUIRE(accel);
  REQUIRE(DestroyAcceleratorTable(accel));
  HBITMAP strip = LoadBitmap(nullptr, MAKEINTRESOURCE(100 /* BITMAPS */));
  REQUIRE(strip);
  BITMAP info{};
  REQUIRE(GetObject(strip, sizeof(info), &info) == sizeof(info));
  REQUIRE(info.bmWidth == 288);
  REQUIRE(info.bmHeight == 55);
  REQUIRE(DeleteObject(strip));

  HMENU frameMenu = LoadMenu(nullptr, MAKEINTRESOURCE(500 /* FRAMEMENU */));
  REQUIRE(frameMenu);
  REQUIRE(GetMenuItemCount(frameMenu) >= 6);
  HMENU fileMenu = GetSubMenu(frameMenu, 0);
  REQUIRE(fileMenu);
  // The UnDOS File menu drops the NT-era commands (Edit, links, compress...).
  REQUIRE(GetMenuItemCount(fileMenu) == 16);
  bool sawSeparator = false;
  for (auto &entry : fakeMenus[(uint32_t)(uintptr_t)fileMenu])
    if (entry.first & UI_MENU_SEPARATOR) sawSeparator = true;
  REQUIRE(sawSeparator);
  REQUIRE(LoadMenu(nullptr, "CTXMENU"));
  REQUIRE(LoadMenu(nullptr, "NOSUCHMENU") == nullptr);
  REQUIRE(InsertMenu(fileMenu, (UINT)-1, MF_BYPOSITION, 9999, "End"));
  REQUIRE_FALSE(InsertMenu(fileMenu, 0, MF_BYPOSITION, 9998, "Front"));
  REQUIRE(GetLastError() == ERROR_CALL_NOT_IMPLEMENTED);
  const WORD bad[] = {1, 0};
  REQUIRE(LoadMenuIndirect(bad) == nullptr);
  REQUIRE(GetLastError() == ERROR_INVALID_PARAMETER);

  UINT dialogs = 0, created = 0;
  std::vector<std::string> failures;
  for (UINT i = 0; i < winfile_resources_count; ++i) {
    const UNDOS_RESOURCE &entry = winfile_resources[i];
    if (entry.type != RT_DIALOG) continue;
    ++dialogs;
    HWND dialog = CreateDialogIndirectParam(
        nullptr, static_cast<LPCDLGTEMPLATE>(entry.data), nullptr,
        winfile_dialog_proc, 0);
    if (dialog) {
      ++created;
      REQUIRE(DestroyWindow(dialog));
    } else {
      const DWORD error = GetLastError();
      failures.push_back(std::to_string(reinterpret_cast<uintptr_t>(entry.name)) +
                         ":" + std::to_string(error));
      // Known SDK gaps (Step 3): missing classes (combo box, WINFILE's
      // DialogResize* classes registered by Resize.c), unsupported control
      // styles, and PREFDLG's zero-size control. Anything else would point
      // at a malformed template.
      CHECK((error == ERROR_CLASS_DOES_NOT_EXIST || error == ERROR_CALL_NOT_IMPLEMENTED ||
             error == ERROR_INVALID_PARAMETER));
    }
  }
  INFO("failed dialogs (id:error): " << [&] {
    std::string all;
    for (const auto &f : failures) all += f + " ";
    return all;
  }());
  REQUIRE(dialogs == 41);
  REQUIRE(created >= 24);
}
