#define WIN32_LEAN_AND_MEAN
#include "vp9desktop.h"

#include <dwmapi.h>
#include <roapi.h>
#include <windows.ui.viewmanagement.h>
#include <wrl/client.h>

static BOOL dark_app_theme(void) {
  HIGHCONTRASTW contrast = {sizeof contrast, 0, nullptr};
  if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof contrast, &contrast, 0) &&
      (contrast.dwFlags & HCF_HIGHCONTRASTON)) return FALSE;
  if (FAILED(RoInitialize(RO_INIT_SINGLETHREADED))) return FALSE;

  namespace settings = ABI::Windows::UI::ViewManagement;
  using Microsoft::WRL::ComPtr;
  BOOL dark = FALSE;
  {
    const wchar_t name[] = L"Windows.UI.ViewManagement.UISettings";
    HSTRING_HEADER storage;
    HSTRING class_name;
    ComPtr<IInspectable> instance;
    ComPtr<settings::IUISettings3> ui;
    ABI::Windows::UI::Color foreground{};
    if (SUCCEEDED(WindowsCreateStringReference(name, ARRAYSIZE(name) - 1, &storage, &class_name)) &&
        SUCCEEDED(RoActivateInstance(class_name, &instance)) && SUCCEEDED(instance.As(&ui)) &&
        SUCCEEDED(ui->GetColorValue(settings::UIColorType_Foreground, &foreground))) {
      // A light foreground in Windows UISettings implies a dark app palette.
      dark = 5 * foreground.G + 2 * foreground.R + foreground.B > 8 * 128;
    }
  }
  RoUninitialize();
  return dark;
}

void vp9_apply_caption_theme(HWND window) {
  BOOL dark = dark_app_theme();
  BOOL previous;
  if (FAILED(DwmGetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE,
                                   &previous, sizeof previous)) || previous != dark) {
    DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
  }
}

