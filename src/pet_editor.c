#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>

/* T800 sysinfo.bin (2048 bytes, loaded at 0x80896280)
 * g_Petuseinfo (68 bytes, 0x808B2640) is saved at offset 0x340 (0x808965C0):
 *   +0x04 (0x344): uint8_t PetGrade                (valid 1..10, clamped by firmware 0x80054AD0)
 *   +0x05 (0x345): uint8_t gFirstInPetAfterUpgrade (0 or 1: play upgrade animation on next entry)
 *   +0x06 (0x346): uint8_t PetStarNum              (valid 0..4, 5 stars = level up)
 */
#define SYSINFO_SIZE         2048
#define OFF_PET_GRADE        0x344
#define OFF_PET_UPGRADE_ANIM 0x345
#define OFF_PET_STARS        0x346

#define ID_EDIT_PATH    101
#define ID_BTN_BROWSE   102
#define ID_COMBO_GRADE  103
#define ID_COMBO_STARS  104
#define ID_CHK_ANIM     105
#define ID_BTN_LV1      106
#define ID_BTN_LV5      107
#define ID_BTN_LV10     108
#define ID_BTN_RELOAD   109
#define ID_BTN_SAVE     110
#define ID_LBL_STATUS   111

static HWND g_hPath   = NULL;
static HWND g_hGrade  = NULL;
static HWND g_hStars  = NULL;
static HWND g_hAnim   = NULL;
static HWND g_hStatus = NULL;
static wchar_t g_file_path[MAX_PATH] = {0};

static void set_status(const wchar_t *msg) {
    if (g_hStatus) SetWindowTextW(g_hStatus, msg);
}

static bool read_pet_from_file(const wchar_t *path, int *out_grade, int *out_stars, int *out_anim, wchar_t *err, size_t err_cap) {
    FILE *f = _wfopen(path, L"rb");
    if (!f) {
        if (err) _snwprintf(err, err_cap, L"无法打开文件：%s\n请确认 sysinfo.bin 已存在（至少运行一次模拟器后生成）。", path);
        return false;
    }
    uint8_t buf[SYSINFO_SIZE];
    size_t n = fread(buf, 1, SYSINFO_SIZE, f);
    fclose(f);
    if (n != SYSINFO_SIZE) {
        if (err) _snwprintf(err, err_cap, L"文件大小不正确（实际 %zu 字节，应为 2048 字节）。", n);
        return false;
    }
    int grade = buf[OFF_PET_GRADE];
    if (grade < 1) grade = 1;
    if (grade > 10) grade = 10;
    int stars = buf[OFF_PET_STARS];
    if (stars > 4) stars = 4;
    int anim = buf[OFF_PET_UPGRADE_ANIM] ? 1 : 0;

    if (out_grade) *out_grade = grade;
    if (out_stars) *out_stars = stars;
    if (out_anim)  *out_anim  = anim;
    return true;
}

static bool write_pet_to_file(const wchar_t *path, int grade, int stars, int anim, wchar_t *err, size_t err_cap) {
    if (grade < 1) grade = 1;
    if (grade > 10) grade = 10;
    if (stars < 0) stars = 0;
    if (stars > 4) stars = 4;
    anim = anim ? 1 : 0;

    FILE *f = _wfopen(path, L"rb");
    if (!f) {
        if (err) _snwprintf(err, err_cap, L"无法读取文件：%s", path);
        return false;
    }
    uint8_t buf[SYSINFO_SIZE];
    size_t n = fread(buf, 1, SYSINFO_SIZE, f);
    fclose(f);
    if (n != SYSINFO_SIZE) {
        if (err) _snwprintf(err, err_cap, L"文件大小不正确（实际 %zu 字节，应为 2048 字节）。", n);
        return false;
    }

    /* Create one-time backup sysinfo.bin.bak if not already present */
    wchar_t bak_path[MAX_PATH + 8];
    _snwprintf(bak_path, MAX_PATH + 8, L"%s.bak", path);
    FILE *fbak_chk = _wfopen(bak_path, L"rb");
    if (fbak_chk) {
        fclose(fbak_chk);
    } else {
        FILE *fbak = _wfopen(bak_path, L"wb");
        if (fbak) {
            fwrite(buf, 1, SYSINFO_SIZE, fbak);
            fclose(fbak);
        }
    }

    buf[OFF_PET_GRADE]        = (uint8_t)grade;
    buf[OFF_PET_STARS]        = (uint8_t)stars;
    buf[OFF_PET_UPGRADE_ANIM] = (uint8_t)anim;

    FILE *fw = _wfopen(path, L"wb");
    if (!fw) {
        if (err) _snwprintf(err, err_cap, L"无法写入文件：%s\n请检查文件是否被占用或只读。", path);
        return false;
    }
    size_t nw = fwrite(buf, 1, SYSINFO_SIZE, fw);
    fclose(fw);
    if (nw != SYSINFO_SIZE) {
        if (err) _snwprintf(err, err_cap, L"写入不完整（写入 %zu / 2048 字节）。", nw);
        return false;
    }
    return true;
}

static void load_into_ui(HWND hwnd, bool show_error_box) {
    GetWindowTextW(g_hPath, g_file_path, MAX_PATH);
    int grade = 1, stars = 0, anim = 0;
    wchar_t err[512] = {0};
    if (!read_pet_from_file(g_file_path, &grade, &stars, &anim, err, 512)) {
        set_status(L"未加载：请点击“浏览...”选择有效的 sysinfo.bin");
        if (show_error_box) MessageBoxW(hwnd, err, L"读取失败", MB_OK | MB_ICONWARNING);
        return;
    }
    SendMessageW(g_hGrade, CB_SETCURSEL, (WPARAM)(grade - 1), 0);
    SendMessageW(g_hStars, CB_SETCURSEL, (WPARAM)stars, 0);
    SendMessageW(g_hAnim, BM_SETCHECK, anim ? BST_CHECKED : BST_UNCHECKED, 0);

    wchar_t st[160];
    _snwprintf(st, 160, L"已读取：当前 %d 级，%d 颗星%s", grade, stars, anim ? L"（待播升级动画）" : L"");
    set_status(st);
}

static void save_from_ui(HWND hwnd) {
    GetWindowTextW(g_hPath, g_file_path, MAX_PATH);
    int grade = (int)SendMessageW(g_hGrade, CB_GETCURSEL, 0, 0) + 1;
    int stars = (int)SendMessageW(g_hStars, CB_GETCURSEL, 0, 0);
    int anim  = (SendMessageW(g_hAnim, BM_GETCHECK, 0, 0) == BST_CHECKED) ? 1 : 0;

    wchar_t err[512] = {0};
    if (!write_pet_to_file(g_file_path, grade, stars, anim, err, 512)) {
        MessageBoxW(hwnd, err, L"保存失败", MB_OK | MB_ICONERROR);
        return;
    }
    wchar_t st[160];
    _snwprintf(st, 160, L"保存成功：%d 级，%d 颗星（重启模拟器后生效）", grade, stars);
    set_status(st);

    wchar_t msg[256];
    _snwprintf(msg, 256,
        L"宠物存档已成功修改！\n\n"
        L"• 宠物等级：%d 级\n"
        L"• 当前星星：%d 颗\n"
        L"• 升级动画：%s\n\n"
        L"提示：若模拟器正在运行，请关闭并重新打开 t800_emu.exe 即可生效。",
        grade, stars, anim ? L"开启" : L"关闭");
    MessageBoxW(hwnd, msg, L"修改成功", MB_OK | MB_ICONINFORMATION);
}

static void browse_file(HWND hwnd) {
    wchar_t buf[MAX_PATH] = {0};
    GetWindowTextW(g_hPath, buf, MAX_PATH);
    OPENFILENAMEW ofn = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner   = hwnd;
    ofn.lpstrFilter = L"T800 存档文件 (sysinfo.bin)\0sysinfo.bin;*.bin\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile   = buf;
    ofn.nMaxFile    = MAX_PATH;
    ofn.Flags       = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    ofn.lpstrTitle  = L"选择 T800 模拟器存档 (sysinfo.bin)";
    if (GetOpenFileNameW(&ofn)) {
        SetWindowTextW(g_hPath, buf);
        load_into_ui(hwnd, true);
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == ID_BTN_BROWSE) {
            browse_file(hwnd);
        } else if (id == ID_BTN_RELOAD) {
            load_into_ui(hwnd, true);
        } else if (id == ID_BTN_SAVE) {
            save_from_ui(hwnd);
        } else if (id == ID_BTN_LV1) {
            SendMessageW(g_hGrade, CB_SETCURSEL, 0, 0);
            SendMessageW(g_hStars, CB_SETCURSEL, 0, 0);
        } else if (id == ID_BTN_LV5) {
            SendMessageW(g_hGrade, CB_SETCURSEL, 4, 0);
        } else if (id == ID_BTN_LV10) {
            SendMessageW(g_hGrade, CB_SETCURSEL, 9, 0);
            SendMessageW(g_hStars, CB_SETCURSEL, 4, 0);
        }
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void get_default_sysinfo_path(wchar_t *out, size_t cap) {
    wchar_t exe[MAX_PATH] = {0};
    DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        wchar_t *slash = wcsrchr(exe, L'\\');
        if (!slash) slash = wcsrchr(exe, L'/');
        if (slash) {
            *(slash + 1) = 0;
            _snwprintf(out, cap, L"%ssysinfo.bin", exe);
            return;
        }
    }
    _snwprintf(out, cap, L"sysinfo.bin");
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR lpCmdLine, int nCmdShow) {
    (void)hPrev;
    (void)lpCmdLine;

    /* Support optional CLI mode: pet_editor.exe --grade N [--stars S] [--anim 0|1] [path] */
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1) {
        int cli_grade = -1, cli_stars = -1, cli_anim = -1;
        wchar_t cli_path[MAX_PATH] = {0};
        get_default_sysinfo_path(cli_path, MAX_PATH);
        for (int i = 1; i < argc; i++) {
            if (wcscmp(argv[i], L"--grade") == 0 && i + 1 < argc) {
                cli_grade = _wtoi(argv[++i]);
            } else if (wcscmp(argv[i], L"--stars") == 0 && i + 1 < argc) {
                cli_stars = _wtoi(argv[++i]);
            } else if (wcscmp(argv[i], L"--anim") == 0 && i + 1 < argc) {
                cli_anim = _wtoi(argv[++i]);
            } else if (argv[i][0] != L'-') {
                wcsncpy(cli_path, argv[i], MAX_PATH - 1);
            }
        }
        LocalFree(argv);
        if (cli_grade >= 1 || cli_stars >= 0 || cli_anim >= 0) {
            int g = 1, s = 0, a = 0;
            if (!read_pet_from_file(cli_path, &g, &s, &a, NULL, 0)) return 1;
            if (cli_grade >= 1) g = cli_grade;
            if (cli_stars >= 0) s = cli_stars;
            if (cli_anim  >= 0) a = cli_anim;
            return write_pet_to_file(cli_path, g, s, a, NULL, 0) ? 0 : 2;
        }
    } else if (argv) {
        LocalFree(argv);
    }

    WNDCLASSW wc = {0};
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"BBKT800PetEditor";
    RegisterClassW(&wc);

    RECT rc = {0, 0, 420, 290};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);

    int ww = rc.right - rc.left;
    int wh = rc.bottom - rc.top;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - ww) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - wh) / 2;

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"步步高 T800 宠物等级修改器",
        style | WS_VISIBLE, sx, sy, ww, wh, NULL, NULL, hInst, NULL);
    if (!hwnd) return 1;

    HFONT font = CreateFontW(
        -14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        GB2312_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
    if (!font) font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);

    #define SETF(h) SendMessageW((h), WM_SETFONT, (WPARAM)font, TRUE)

    HWND l1 = CreateWindowExW(0, L"STATIC", L"存档文件 (sysinfo.bin)：",
        WS_CHILD | WS_VISIBLE, 16, 16, 200, 20, hwnd, NULL, hInst, NULL);
    SETF(l1);

    g_hPath = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 16, 38, 306, 26, hwnd, (HMENU)ID_EDIT_PATH, hInst, NULL);
    SETF(g_hPath);

    HWND bBrowse = CreateWindowExW(0, L"BUTTON", L"浏览...",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 328, 38, 76, 26, hwnd, (HMENU)ID_BTN_BROWSE, hInst, NULL);
    SETF(bBrowse);

    HWND grp = CreateWindowExW(0, L"BUTTON", L"宠物属性修改",
        WS_CHILD | WS_VISIBLE | BS_GROUPBOX, 16, 74, 388, 134, hwnd, NULL, hInst, NULL);
    SETF(grp);

    HWND lGrade = CreateWindowExW(0, L"STATIC", L"宠物等级 (1 ~ 10 级)：",
        WS_CHILD | WS_VISIBLE, 30, 102, 145, 22, hwnd, NULL, hInst, NULL);
    SETF(lGrade);

    g_hGrade = CreateWindowExW(0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
        178, 98, 110, 240, hwnd, (HMENU)ID_COMBO_GRADE, hInst, NULL);
    SETF(g_hGrade);
    for (int i = 1; i <= 10; i++) {
        wchar_t item[32];
        _snwprintf(item, 32, L"%d 级%s", i, (i == 10) ? L" (满级)" : L"");
        SendMessageW(g_hGrade, CB_ADDSTRING, 0, (LPARAM)item);
    }

    HWND bLv1 = CreateWindowExW(0, L"BUTTON", L"1级",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 296, 98, 44, 25, hwnd, (HMENU)ID_BTN_LV1, hInst, NULL);
    HWND bLv10 = CreateWindowExW(0, L"BUTTON", L"满级",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 344, 98, 48, 25, hwnd, (HMENU)ID_BTN_LV10, hInst, NULL);
    SETF(bLv1);
    SETF(bLv10);

    HWND lStars = CreateWindowExW(0, L"STATIC", L"当前星星数 (0 ~ 4 颗)：",
        WS_CHILD | WS_VISIBLE, 30, 138, 145, 22, hwnd, NULL, hInst, NULL);
    SETF(lStars);

    g_hStars = CreateWindowExW(0, L"COMBOBOX", L"",
        WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
        178, 134, 110, 160, hwnd, (HMENU)ID_COMBO_STARS, hInst, NULL);
    SETF(g_hStars);
    for (int i = 0; i <= 4; i++) {
        wchar_t item[32];
        _snwprintf(item, 32, L"%d 颗星", i);
        SendMessageW(g_hStars, CB_ADDSTRING, 0, (LPARAM)item);
    }

    HWND bLv5 = CreateWindowExW(0, L"BUTTON", L"设5级",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 296, 134, 96, 25, hwnd, (HMENU)ID_BTN_LV5, hInst, NULL);
    SETF(bLv5);

    g_hAnim = CreateWindowExW(0, L"BUTTON", L"下次进入宠物乐园时播放升级庆祝动画",
        WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX, 30, 172, 340, 22, hwnd, (HMENU)ID_CHK_ANIM, hInst, NULL);
    SETF(g_hAnim);

    HWND bReload = CreateWindowExW(0, L"BUTTON", L"重新读取",
        WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 16, 218, 110, 34, hwnd, (HMENU)ID_BTN_RELOAD, hInst, NULL);
    SETF(bReload);

    HWND bSave = CreateWindowExW(0, L"BUTTON", L"保存修改",
        WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 274, 218, 130, 34, hwnd, (HMENU)ID_BTN_SAVE, hInst, NULL);
    SETF(bSave);

    g_hStatus = CreateWindowExW(0, L"STATIC", L"就绪",
        WS_CHILD | WS_VISIBLE, 16, 260, 388, 22, hwnd, (HMENU)ID_LBL_STATUS, hInst, NULL);
    SETF(g_hStatus);

    get_default_sysinfo_path(g_file_path, MAX_PATH);
    SetWindowTextW(g_hPath, g_file_path);
    load_into_ui(hwnd, false);

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    DeleteObject(font);
    return 0;
}
