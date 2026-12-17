//{{NO_DEPENDENCIES}}
// Microsoft Visual C++ generated include file.
// Used by WARP!.rc

#define IDS_APP_TITLE			103

#define IDR_MAINFRAME			128
#define IDD_WARP_DIALOG	102
#define IDD_ABOUTBOX			103
#define IDM_ABOUT				104
#define IDM_EXIT				105
#define IDI_WARP			107
#define IDI_SMALL				108
#define IDC_WARP			109
#define IDC_MYICON				2
#define IDR_APP_CATALOG			150   // RCDATA: data\app_catalog.json

#define WM_TRAYICON				(WM_USER + 1)
#define IDM_TRAY_OPEN			200
#define IDM_TRAY_EXIT			201
#define IDC_STATUS_TEXT			202
#define IDM_TRAY_STATUS			210
#define IDM_TRAY_PAUSE_1H		211
#define IDM_TRAY_PAUSE_TOMORROW	212
#define IDM_TRAY_RESUME			213
#define IDM_TRAY_PURGE_15M		214
#define IDM_TRAY_PURGE_1H		215
#define IDM_TRAY_PURGE_TODAY	216
#define IDM_TRAY_PURGE_ALL		217
#define IDT_EVICTION_TIMER		301
#define IDT_SUPERVISOR_TIMER	303

// Private window messages
#define WM_APP_START_UI			(WM_APP + 1)   // worker -> UI: install hooks / UI-thread capture
#define WM_APP_READY			(WM_APP + 2)   // startup finished
#define WM_APP_SHOW				(WM_APP + 3)   // a second instance asked us to show the window
#define WM_APP_SHUTDOWN			(WM_APP + 4)   // installer / shutdown event asked us to exit

// Main window controls
#define IDC_RESPONSE			412
#define IDB_TOGGLE_THEME		413
#define IDB_CLEAR_HISTORY		414
#define IDC_WINDOW_COMBO		450
#define IDC_CHK_DOCUMENTS		451
#define IDC_CHK_IMAGES			452
#define IDC_CHK_APPS			453
#define IDC_CHK_WEB				454
#define IDC_CHK_DETAILED		455
#define IDC_CHK_RAW_JSON		456
#define IDB_SHOW_ACTIVITY		457
#define IDB_SUMMARIZE_CONTEXT	458
#define IDB_CONTEXT_HISTORY		459
#define IDC_EDIT_SEARCH			460
#define IDB_SEARCH				461
#define IDB_SHOW_STATUS			462

#ifndef IDC_STATIC
#define IDC_STATIC				-1
#endif
// Next default values for new objects
//
#ifdef APSTUDIO_INVOKED
#ifndef APSTUDIO_READONLY_SYMBOLS

#define _APS_NO_MFC					130
#define _APS_NEXT_RESOURCE_VALUE	129
#define _APS_NEXT_COMMAND_VALUE		32771
#define _APS_NEXT_CONTROL_VALUE		1000
#define _APS_NEXT_SYMED_VALUE		110
#endif
#endif
