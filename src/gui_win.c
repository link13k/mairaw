/* SPDX-License-Identifier: Apache-2.0 */
/* MaiRaw: Windows graphical interface (included by mairaw.c, Windows only).
 * The user builds a list (Add files / Add folder / drag and drop), chooses the destination, then clicks Start.
 * .ARW (and other) files are compressed to .mair; .mair files are restored. Existing outputs are reported before
 * anything starts (replace / skip / cancel). Work runs in a background thread; one row per file shows its state. */
#include <commdlg.h>
#include <shlobj.h>
#include <commctrl.h>

enum { ID_ADDF = 101, ID_ADDD, ID_REMOVE, ID_CLEAR, ID_LIST, ID_SAME, ID_OTHER, ID_DEST, ID_BROWSE, ID_PROG, ID_START, ID_STATUS };
#define WM_TASK (WM_APP + 1)
#define WM_DONE (WM_APP + 2)

static int g_fr;
#define TR(en, fr) (g_fr ? L##fr : L##en)

enum { ST_WAIT, ST_RUN, ST_OK, ST_FAIL, ST_SKIP };
typedef struct { char *src, *root, *dst; int pack, state, skip, todo; double in_mb, out_mb; } gtask;
static gtask *g_t;
static int g_n, g_cap;
static HWND g_wnd, g_list, g_dest, g_status, g_prog, g_start;
static HFONT g_font, g_bold, g_big;
static int g_busy, g_dpi = 96;
static volatile LONG g_stop;
static wchar_t g_wb[8192];

static int S(int v) { return MulDiv(v, g_dpi, 96); }
static char *w2u(const wchar_t *w) {
    int l = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *u = malloc((size_t)l + 1);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, u, l, NULL, NULL);
    return u;
}
static const wchar_t *u2w(const char *u) { MultiByteToWideChar(CP_UTF8, 0, u, -1, g_wb, 8192); return g_wb; }
static char *dupstr(const char *s) { size_t l = strlen(s) + 1; char *d = malloc(l); memcpy(d, s, l); return d; }
static size_t base_off(const char *p) { size_t b = strlen(p); while (b > 0 && p[b - 1] != '/' && p[b - 1] != '\\') b--; return b; }

static void cell(int row, int col, const wchar_t *txt) {
    LVITEMW it;
    memset(&it, 0, sizeof it);
    it.iSubItem = col;
    it.pszText = (wchar_t *)txt;
    SendMessageW(g_list, LVM_SETITEMTEXTW, (WPARAM)row, (LPARAM)&it);
}
static void status(const wchar_t *w) { SetWindowTextW(g_status, w); }

/* ------------------------------------------------------------------ liste */
static int add_task(const char *src, const char *root, int pack) {
    for (int i = 0; i < g_n; i++) if (!strcmp(g_t[i].src, src)) return 0;
    if (g_n == g_cap) g_t = realloc(g_t, sizeof(gtask) * (size_t)(g_cap = g_cap ? 2 * g_cap : 64));
    gtask *t = &g_t[g_n];
    memset(t, 0, sizeof *t);
    t->src = dupstr(src);
    t->root = root ? dupstr(root) : NULL;
    t->pack = pack;
    t->in_mb = file_mb(src);
    char name[8400];
    if (root) snprintf(name, sizeof name, "%s\\%s", root + base_off(root), src + base_off(src));
    else snprintf(name, sizeof name, "%s", src + base_off(src));
    LVITEMW it;
    memset(&it, 0, sizeof it);
    it.mask = LVIF_TEXT;
    it.iItem = g_n;
    it.pszText = (wchar_t *)u2w(name);
    SendMessageW(g_list, LVM_INSERTITEMW, 0, (LPARAM)&it);
    cell(g_n, 1, pack ? TR("Compress", "Compresser") : TR("Restore", "Restaurer"));
    wchar_t w[64];
    _snwprintf(w, 64, L"%.1f MB", t->in_mb);
    cell(g_n, 2, w);
    cell(g_n, 3, TR("Waiting", "En attente"));
    g_n++;
    return 1;
}
static void add_path(const char *p0) {
    char p[8400];
    snprintf(p, sizeof p, "%s", p0);
    size_t l = strlen(p);
    while (l > 3 && (p[l - 1] == '/' || p[l - 1] == '\\')) p[--l] = 0;
    int k = path_kind(p), added = 0;
    if (k == 1) added = add_task(p, NULL, !ends_with(p, ".mair"));
    else if (k == 2) {
        int pack = !ends_with(p, "_mair");
        slist s = {0};
        if (!lister(p, &s)) {
            for (int i = 0; i < s.n; i++) {
                char src[8400];
                int isa = ends_with(s.v[i], ".mair");
                if (pack != isa) { snprintf(src, sizeof src, "%s\\%s", p, s.v[i]); added += add_task(src, p, pack); }
                free(s.v[i]);
            }
            free(s.v);
        }
        if (!added) MessageBoxW(g_wnd, TR("No new file to process in this folder.", "Aucun nouveau fichier à traiter dans ce dossier."), L"MaiRaw", MB_ICONINFORMATION);
    }
    wchar_t w[200];
    _snwprintf(w, 200, TR("%d file(s) in the list. Click Start when ready.", "%d fichier(s) dans la liste. Cliquez sur Démarrer quand vous êtes prêt."), g_n);
    status(w);
}
static void remove_row(int i) {
    free(g_t[i].src); free(g_t[i].root); free(g_t[i].dst);
    memmove(g_t + i, g_t + i + 1, sizeof(gtask) * (size_t)(g_n - i - 1));
    g_n--;
    SendMessageW(g_list, LVM_DELETEITEM, (WPARAM)i, 0);
}

/* ------------------------------------------------------------------ destination de chaque fichier */
static void compute_dst(gtask *t, const char *dest) {
    char pre[8400], d[8400];
    const char *ref = t->root ? t->root : t->src;
    size_t b0 = base_off(ref);
    if (dest) snprintf(pre, sizeof pre, "%s\\", dest); else snprintf(pre, sizeof pre, "%.*s", (int)b0, ref);
    const char *fn = t->src + base_off(t->src);
    size_t fl = strlen(fn);
    if (t->root) {
        const char *rn = ref + b0;
        size_t rl = strlen(rn);
        if (t->pack) snprintf(d, sizeof d, "%s%s_mair\\%s.mair", pre, rn, fn);
        else snprintf(d, sizeof d, "%s%.*s_restored\\%.*s", pre, (int)(rl - 5), rn, (int)(fl - 5), fn);
    } else {
        if (t->pack) snprintf(d, sizeof d, "%s%s.mair", pre, fn);
        else snprintf(d, sizeof d, "%s%.*s", pre, (int)(fl - 5), fn);
    }
    free(t->dst);
    t->dst = dupstr(d);
}

/* ------------------------------------------------------------------ travail */
static DWORD WINAPI gui_worker(LPVOID arg) {
    (void)arg;
    for (int i = 0; i < g_n; i++) {
        gtask *t = &g_t[i];
        if (!t->todo) continue;
        if (g_stop) break;
        if (t->skip) { t->state = ST_SKIP; PostMessageW(g_wnd, WM_TASK, (WPARAM)i, 0); continue; }
        t->state = ST_RUN;
        PostMessageW(g_wnd, WM_TASK, (WPARAM)i, 0);
        if (t->root) { char dir[8400]; snprintf(dir, sizeof dir, "%.*s", (int)base_off(t->dst) - 1, t->dst); creer_dossier(dir); }
        int r = one_file(t->pack, t->src, t->dst);
        t->out_mb = r ? 0 : file_mb(t->dst);
        t->state = r ? ST_FAIL : ST_OK;
        PostMessageW(g_wnd, WM_TASK, (WPARAM)i, 0);
    }
    PostMessageW(g_wnd, WM_DONE, 0, 0);
    return 0;
}

static void set_busy(int b) {
    g_busy = b;
    int ids[] = {ID_ADDF, ID_ADDD, ID_REMOVE, ID_CLEAR, ID_SAME, ID_OTHER};
    for (int i = 0; i < 6; i++) EnableWindow(GetDlgItem(g_wnd, ids[i]), !b);
    int other = IsDlgButtonChecked(g_wnd, ID_OTHER) == BST_CHECKED;
    EnableWindow(g_dest, !b && other);
    EnableWindow(GetDlgItem(g_wnd, ID_BROWSE), !b && other);
    SetWindowTextW(g_start, b ? TR("Stop", "Arrêter") : TR("Start", "Démarrer"));
}

static void on_start(void) {
    if (g_busy) { InterlockedExchange(&g_stop, 1); status(TR("Stopping after the current file...", "Arrêt après le fichier en cours...")); return; }
    if (!g_n) { MessageBoxW(g_wnd, TR("Add files or a folder first.", "Ajoutez d'abord des fichiers ou un dossier."), L"MaiRaw", MB_ICONINFORMATION); return; }
    char *dest = NULL;
    if (IsDlgButtonChecked(g_wnd, ID_OTHER) == BST_CHECKED) {
        wchar_t w[4096];
        GetWindowTextW(g_dest, w, 4096);
        dest = w2u(w);
        if (!dest[0] || path_kind(dest) != 2) {
            MessageBoxW(g_wnd, TR("Please choose an existing destination folder.", "Choisissez un dossier de destination existant."), L"MaiRaw", MB_ICONWARNING);
            free(dest);
            return;
        }
    }
    int todo = 0, conflicts = 0;
    wchar_t list[2048] = L"";
    for (int i = 0; i < g_n; i++) {
        gtask *t = &g_t[i];
        t->todo = t->state != ST_OK;
        t->skip = 0;
        if (!t->todo) continue;
        compute_dst(t, dest);
        todo++;
        if (path_kind(t->dst)) {
            if (++conflicts <= 6) { wcsncat(list, L"\x2022 ", 2047 - wcslen(list)); wcsncat(list, u2w(t->dst), 2047 - wcslen(list)); wcsncat(list, L"\n", 2047 - wcslen(list)); }
            t->skip = 1;
        }
    }
    free(dest);
    if (!todo) { MessageBoxW(g_wnd, TR("Everything in the list is already done.", "Tout est déjà fait dans la liste."), L"MaiRaw", MB_ICONINFORMATION); return; }
    if (conflicts) {
        static wchar_t msg[4096];
        _snwprintf(msg, 4096, TR("%d file(s) already exist at the destination:\n\n%ls%ls\nYes: replace them\nNo: skip them (keep the existing files)\nCancel: do nothing",
                                 "%d fichier(s) existent déjà à la destination :\n\n%ls%ls\nOui : les remplacer\nNon : les ignorer (garder les fichiers existants)\nAnnuler : ne rien faire"),
                   conflicts, list, conflicts > 6 ? L"\x2026\n" : L"");
        int a = MessageBoxW(g_wnd, msg, TR("Files already exist", "Fichiers déjà existants"), MB_YESNOCANCEL | MB_ICONWARNING);
        if (a == IDCANCEL) return;
        if (a == IDYES) for (int i = 0; i < g_n; i++) g_t[i].skip = 0;
    }
    SendMessageW(g_prog, PBM_SETRANGE32, 0, todo);
    SendMessageW(g_prog, PBM_SETPOS, 0, 0);
    InterlockedExchange(&g_stop, 0);
    set_busy(1);
    status(TR("Working... each file is verified before it is written.", "Traitement en cours... chaque fichier est vérifié avant d'être écrit."));
    HANDLE h = CreateThread(NULL, 0, gui_worker, NULL, 0, NULL);
    if (h) CloseHandle(h); else set_busy(0);
}

static void on_task(int i) {
    gtask *t = &g_t[i];
    wchar_t w[128];
    switch (t->state) {
    case ST_RUN: cell(i, 3, TR("Working...", "En cours...")); SendMessageW(g_list, LVM_ENSUREVISIBLE, (WPARAM)i, FALSE); return;
    case ST_OK:
        if (t->pack) _snwprintf(w, 128, TR("\x2713 Done: %.1f MB (%+.0f%%)", "\x2713 Fait : %.1f MB (%+.0f %%)"), t->out_mb, t->in_mb > 0 ? 100.0 * (t->out_mb / t->in_mb - 1) : 0.0);
        else _snwprintf(w, 128, TR("\x2713 Restored: %.1f MB", "\x2713 Restauré : %.1f MB"), t->out_mb);
        cell(i, 3, w);
        break;
    case ST_FAIL: cell(i, 3, TR("\x2717 FAILED", "\x2717 ÉCHEC")); break;
    case ST_SKIP: cell(i, 3, TR("Skipped (already exists)", "Ignoré (existe déjà)")); break;
    }
    SendMessageW(g_prog, PBM_DELTAPOS, 1, 0);
}

static void on_done(void) {
    int ok = 0, fail = 0, skip = 0, wait = 0;
    double din = 0, dout = 0;
    for (int i = 0; i < g_n; i++) {
        gtask *t = &g_t[i];
        if (!t->todo) continue;
        if (t->state == ST_OK) { ok++; if (t->pack) { din += t->in_mb; dout += t->out_mb; } }
        else if (t->state == ST_FAIL) fail++;
        else if (t->state == ST_SKIP) skip++;
        else wait++;
    }
    set_busy(0);
    static wchar_t m[1024];
    int n = _snwprintf(m, 1024, TR("%d file(s) done", "%d fichier(s) traité(s)"), ok);
    if (din > 0) n += _snwprintf(m + n, 1024 - n, TR(", %.1f MB saved (%.0f%%)", ", %.1f MB gagnés (%.0f %%)"), din - dout, 100.0 * (1 - dout / din));
    if (fail) n += _snwprintf(m + n, 1024 - n, TR(", %d failed", ", %d en échec"), fail);
    if (skip) n += _snwprintf(m + n, 1024 - n, TR(", %d skipped", ", %d ignoré(s)"), skip);
    if (wait) n += _snwprintf(m + n, 1024 - n, TR(", %d not started (stopped)", ", %d non traité(s) (arrêt)"), wait);
    _snwprintf(m + n, 1024 - n, L".");
    status(m);
    MessageBoxW(g_wnd, m, TR("MaiRaw: finished", "MaiRaw : terminé"), fail ? MB_ICONWARNING : MB_ICONINFORMATION);
}

/* ------------------------------------------------------------------ dialogues */
static int pick_folder(const wchar_t *title, wchar_t *out) {
    BROWSEINFOW bi;
    memset(&bi, 0, sizeof bi);
    bi.hwndOwner = g_wnd;
    bi.lpszTitle = title;
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return 0;
    int ok = SHGetPathFromIDListW(pidl, out);
    CoTaskMemFree(pidl);
    return ok;
}
static void on_add_files(void) {
    static wchar_t buf[65536];
    OPENFILENAMEW of;
    memset(&of, 0, sizeof of);
    buf[0] = 0;
    of.lStructSize = sizeof of;
    of.hwndOwner = g_wnd;
    of.lpstrFilter = g_fr ? L"Photos RAW et archives MaiRaw (*.arw, *.mair)\0*.arw;*.mair\0Tous les fichiers (*.*)\0*.*\0"
                          : L"RAW photos and MaiRaw archives (*.arw, *.mair)\0*.arw;*.mair\0All files (*.*)\0*.*\0";
    of.lpstrFile = buf;
    of.nMaxFile = 65536;
    of.lpstrTitle = TR("Add files: .ARW to compress, .mair to restore", "Ajouter des fichiers : .ARW à compresser, .mair à restaurer");
    of.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&of)) return;
    wchar_t *dir = buf, *p = buf + wcslen(buf) + 1;
    if (!*p) { char *u = w2u(dir); add_path(u); free(u); return; }
    for (; *p; p += wcslen(p) + 1) {
        wchar_t full[8192];
        _snwprintf(full, 8192, L"%ls\\%ls", dir, p);
        full[8191] = 0;
        char *u = w2u(full);
        add_path(u);
        free(u);
    }
}
static void on_add_folder(void) {
    wchar_t w[MAX_PATH];
    if (!pick_folder(TR("Add a folder: a normal folder is compressed, a \"..._mair\" folder is restored.",
                         "Ajouter un dossier : un dossier normal est compressé, un dossier « ..._mair » est restauré."), w)) return;
    char *u = w2u(w);
    add_path(u);
    free(u);
}

/* ------------------------------------------------------------------ fenetre */
static HWND mk(const wchar_t *cls, const wchar_t *txt, DWORD st, int x, int y, int w, int h, int id, HFONT f) {
    HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | st, S(x), S(y), S(w), S(h), g_wnd, (HMENU)(INT_PTR)id, GetModuleHandleW(NULL), NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)(f ? f : g_font), TRUE);
    return c;
}
static void add_col(int i, const wchar_t *name, int w) {
    LVCOLUMNW c;
    memset(&c, 0, sizeof c);
    c.mask = LVCF_TEXT | LVCF_WIDTH;
    c.pszText = (wchar_t *)name;
    c.cx = S(w);
    SendMessageW(g_list, LVM_INSERTCOLUMNW, (WPARAM)i, (LPARAM)&c);
}

static LRESULT CALLBACK gui_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_wnd = h;
        mk(L"STATIC", TR("MaiRaw \x2014 lossless compression for RAW photos", "MaiRaw \x2014 compression sans perte des photos RAW"), 0, 16, 12, 728, 28, 0, g_bold);
        mk(L"STATIC", TR("1. Add your files    2. Choose where to save them    3. Click Start",
                         "1. Ajoutez vos fichiers    2. Choisissez où les enregistrer    3. Cliquez sur Démarrer"),
           0, 16, 44, 728, 20, 0, NULL);
        mk(L"BUTTON", TR("+ Add files...", "+ Ajouter des fichiers..."), BS_PUSHBUTTON | WS_TABSTOP, 16, 74, 190, 34, ID_ADDF, NULL);
        mk(L"BUTTON", TR("+ Add a folder...", "+ Ajouter un dossier..."), BS_PUSHBUTTON | WS_TABSTOP, 214, 74, 190, 34, ID_ADDD, NULL);
        mk(L"BUTTON", TR("Remove", "Retirer"), BS_PUSHBUTTON | WS_TABSTOP, 524, 74, 106, 34, ID_REMOVE, NULL);
        mk(L"BUTTON", TR("Clear", "Vider"), BS_PUSHBUTTON | WS_TABSTOP, 638, 74, 106, 34, ID_CLEAR, NULL);
        g_list = mk(WC_LISTVIEWW, L"", WS_BORDER | LVS_REPORT | LVS_SHOWSELALWAYS | WS_TABSTOP, 16, 116, 728, 230, ID_LIST, NULL);
        SendMessageW(g_list, LVM_SETEXTENDEDLISTVIEWSTYLE, 0, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        add_col(0, TR("File", "Fichier"), 330);
        add_col(1, TR("Action", "Action"), 100);
        add_col(2, TR("Size", "Taille"), 90);
        add_col(3, TR("Status", "État"), 186);
        mk(L"BUTTON", TR("Save to", "Enregistrer dans"), BS_GROUPBOX, 16, 354, 728, 84, 0, NULL);
        mk(L"BUTTON", TR("The same folder as each original file", "Le même dossier que chaque fichier d'origine"), BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, 30, 376, 500, 22, ID_SAME, NULL);
        mk(L"BUTTON", TR("This folder:", "Ce dossier :"), BS_AUTORADIOBUTTON, 30, 404, 120, 22, ID_OTHER, NULL);
        g_dest = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 154, 403, 470, 24, ID_DEST, NULL);
        mk(L"BUTTON", TR("Browse...", "Parcourir..."), BS_PUSHBUTTON | WS_TABSTOP, 632, 402, 100, 26, ID_BROWSE, NULL);
        g_prog = mk(PROGRESS_CLASSW, L"", 0, 16, 458, 548, 22, ID_PROG, NULL);
        g_start = mk(L"BUTTON", TR("Start", "Démarrer"), BS_DEFPUSHBUTTON | WS_TABSTOP, 580, 448, 164, 44, ID_START, g_big);
        g_status = mk(L"STATIC", TR("Tip: you can also drag files or folders into the list. Your originals are never modified.",
                                    "Astuce : vous pouvez aussi glisser des fichiers ou dossiers dans la liste. Vos originaux ne sont jamais modifiés."),
                      SS_ENDELLIPSIS, 16, 500, 728, 20, ID_STATUS, NULL);
        CheckRadioButton(h, ID_SAME, ID_OTHER, ID_SAME);
        set_busy(0);
        DragAcceptFiles(h, TRUE);
        return 0;
    case WM_DROPFILES: {
        HDROP hd = (HDROP)wp;
        if (!g_busy) {
            UINT n = DragQueryFileW(hd, 0xFFFFFFFF, NULL, 0);
            for (UINT i = 0; i < n; i++) {
                wchar_t w[8192];
                if (DragQueryFileW(hd, i, w, 8192)) { char *u = w2u(w); add_path(u); free(u); }
            }
        }
        DragFinish(hd);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == ID_START) { on_start(); return 0; }
        if (g_busy) return 0;
        switch (LOWORD(wp)) {
        case ID_ADDF: on_add_files(); break;
        case ID_ADDD: on_add_folder(); break;
        case ID_REMOVE:
            for (int i = g_n - 1; i >= 0; i--)
                if (SendMessageW(g_list, LVM_GETITEMSTATE, (WPARAM)i, LVIS_SELECTED) & LVIS_SELECTED) remove_row(i);
            break;
        case ID_CLEAR: while (g_n) remove_row(g_n - 1); SendMessageW(g_prog, PBM_SETPOS, 0, 0); break;
        case ID_SAME: case ID_OTHER: set_busy(0); break;
        case ID_BROWSE: {
            wchar_t w[MAX_PATH];
            if (pick_folder(TR("Choose the destination folder", "Choisissez le dossier de destination"), w)) SetWindowTextW(g_dest, w);
            break;
        }
        }
        return 0;
    case WM_TASK: on_task((int)wp); return 0;
    case WM_DONE: on_done(); return 0;
    case WM_CTLCOLORSTATIC:
        if (GetDlgCtrlID((HWND)lp) != ID_DEST) { SetBkMode((HDC)wp, TRANSPARENT); return (LRESULT)GetSysColorBrush(COLOR_WINDOW); }
        break;
    case WM_CLOSE:
        if (g_busy && MessageBoxW(h, TR("Work is in progress. Quit anyway?", "Un traitement est en cours. Quitter quand même ?"), L"MaiRaw", MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
        DestroyWindow(h);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* comctl32 v6 (style Windows moderne) sans manifeste : contexte d'activation du manifeste de shell32. */
static void init_controls(void) {
    wchar_t dir[MAX_PATH];
    GetSystemDirectoryW(dir, MAX_PATH);
    ACTCTXW a;
    memset(&a, 0, sizeof a);
    a.cbSize = sizeof a;
    a.dwFlags = ACTCTX_FLAG_RESOURCE_NAME_VALID | ACTCTX_FLAG_ASSEMBLY_DIRECTORY_VALID;
    a.lpSource = L"shell32.dll";
    a.lpAssemblyDirectory = dir;
    a.lpResourceName = MAKEINTRESOURCEW(124);
    HANDLE hc = CreateActCtxW(&a);
    if (hc != INVALID_HANDLE_VALUE) { ULONG_PTR c; ActivateActCtx(hc, &c); }
    HMODULE cc = LoadLibraryW(L"comctl32.dll");
    typedef BOOL(WINAPI * icc_fn)(const INITCOMMONCONTROLSEX *);
    icc_fn f = cc ? (icc_fn)(void *)GetProcAddress(cc, "InitCommonControlsEx") : NULL;
    if (f) { INITCOMMONCONTROLSEX ic = {sizeof ic, ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES}; f(&ic); }
}

static int gui_main(void) {
    DWORD ids[4];
    if (GetConsoleProcessList(ids, 4) <= 1) FreeConsole();   /* lance par double-clic : pas de fenetre noire */
    g_gui = 1;
    g_fr = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_FRENCH;
    SetProcessDPIAware();
    init_controls();
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    HDC dc = GetDC(NULL);
    g_dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(NULL, dc);
    g_font = CreateFontW(-S(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_bold = CreateFontW(-S(20), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    g_big = CreateFontW(-S(17), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = gui_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.lpszClassName = L"MaiRawWindow";
    RegisterClassW(&wc);
    RECT r = {0, 0, S(760), S(530)};
    DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, st, FALSE);
    HWND h = CreateWindowExW(0, L"MaiRawWindow", L"MaiRaw 0.3", st, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
                             NULL, NULL, wc.hInstance, NULL);
    ShowWindow(h, SW_SHOWNORMAL);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (IsDialogMessageW(h, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}
