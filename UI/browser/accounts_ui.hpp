#pragma once

// The accounts on this computer: their part of the Account panel, the forms
// that make and change a Local account, and the lock screen. What an account is
// and how its vault opens: source/integration/local_accounts.hpp. Included once
// into zepra_browser.cpp, after the panels.
//
// Every account opens in a window (and process) of its own; this window stays
// with the account it started with.

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <future>
#include <map>
#include <optional>

using LA::AccountStatus;
using UnlockKind = ZepraBrowser::Vault::UnlockKind;

static std::unique_ptr<LA::Store> g_accountStore;     // these three are set by initAccounts
static std::unique_ptr<LA::Session> g_accountSession;
static LA::InUse g_accountInUse;
static bool g_eraseAccountOnQuit = false;
static std::string g_openAfterUnlock;   // the page asked for at start: nothing loads while locked

static const LA::Info& currentAccount() { return g_accountSession->info(); }
static bool isMainAccount() { return currentAccount().kind == LA::Kind::Main; }
static bool accountLocked() { return g_accountSession && g_accountSession->locked(); }

// First thing at start: which account this window is for, and so its folder
static void initAccounts(int argc, char** argv) {
    g_accountStore = std::make_unique<LA::Store>(UD::baseProfileDir());
    g_accountStore->eraseRequested();
    // NeolyxOS Rescue: always Main, in the temporary profile (RELEASE-HOOK recovery)
    std::string asked = ZepraBrowser::Recovery::active() ? std::string(LA::kMainId) : LA::accountArgument(argc, argv);
    LA::Info info;   // Main, unless another one can be had
    for (const std::string& id : {asked, g_accountStore->lastUsed()}) {
        if (id.empty() || id == LA::kMainId) {
            if (!id.empty()) break;
            continue;
        }
        // Another window may be asking for a moment whether it is in use
        for (int i = 0; i < 20 && !g_accountInUse.held(); ++i) {
            if (i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (!g_accountStore->find(id)) break;
            g_accountInUse = LA::InUse(g_accountStore->folder(id), false);
        }
        auto found = g_accountStore->find(id);   // again: it cannot be erased from here on
        if (found && g_accountInUse.held()) {
            info = *found;
            break;
        }
        g_accountInUse = LA::InUse();
    }
    if (info.kind == LA::Kind::Main) g_accountInUse = LA::InUse(g_accountStore->folder(info.id), false);
    UD::setProfileDir(g_accountStore->folder(info.id));
    g_accountStore->setLastUsed(info.id);
    g_accountSession = std::make_unique<LA::Session>(*g_accountStore, info);
    if (info.kind == LA::Kind::Guest) g_accountSession->openGuest();
}

// Last thing before the program ends. True when the account was erased: nothing
// may run after it that could write its files again
static bool finishAccounts() {
    g_accountSession.reset();   // waits for work on the vault
    if (!g_eraseAccountOnQuit) return false;
    g_accountInUse = LA::InUse();
    g_accountStore->eraseRequested();
    return true;
}

// ---------------------------------------------------------------------------
// Opening another account
// ---------------------------------------------------------------------------

static std::string browserProgram() {
#if defined(_WIN32)
    wchar_t path[4096];
    DWORD n = GetModuleFileNameW(nullptr, path, 4096);
    return n && n < 4096 ? std::filesystem::path(std::wstring(path, n)).string() : std::string();
#elif defined(__APPLE__)
    char path[4096];
    uint32_t size = sizeof path;
    return _NSGetExecutablePath(path, &size) == 0 ? path : "";
#else
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec).string();
#endif
}

/// Opens an account in a window of its own; false when it could not
static bool openAccountWindow(const LA::Info& account) {
    if (g_accountStore->inUse(account.id)) {
        showNotice(account.name + " is already open in another window");
        return false;
    }
    std::string program = browserProgram(), argument = "--account=" + account.id;
    bool started = false;
#ifdef _WIN32
    std::string quoted = "\"" + program + "\"";
    started = !program.empty() && _spawnl(_P_NOWAIT, program.c_str(), quoted.c_str(), argument.c_str(), nullptr) != -1;
#else
    const char* args[] = {program.c_str(), argument.c_str(), nullptr};
    pid_t pid = 0;
    started = !program.empty() &&
              posix_spawn(&pid, program.c_str(), nullptr, nullptr, const_cast<char* const*>(args), environ) == 0;
    if (started) std::thread([pid]() { int status; waitpid(pid, &status, 0); }).detach();
#endif
    if (!started) showNotice("Could not open a new window");
    return started;
}

static void openGuestWindow() {
    LA::Info guest;
    if (g_accountStore->guest(guest) != AccountStatus::Ok) showNotice("Could not make the Guest account");
    else openAccountWindow(guest);
}

// ---------------------------------------------------------------------------
// Text fields
// ---------------------------------------------------------------------------

enum class AccountField { NoField, Unlock, Name, Current, Secret, Repeat };
static AccountField g_accountField = AccountField::NoField;   // the focused one
static std::map<AccountField, ZepraBrowser::DevTools::TextField> g_accountTexts;

static std::string accountText(AccountField field) { return g_accountTexts[field].text(); }

static void clearAccountField(AccountField field) {
    auto& text = g_accountTexts[field];
    ZepraBrowser::Vault::wipe(const_cast<std::string&>(text.text()));   // not left behind in memory
    text = {};
}

static void clearAccountFields() {
    for (auto field : {AccountField::Unlock, AccountField::Name, AccountField::Current, AccountField::Secret,
                       AccountField::Repeat}) {
        clearAccountField(field);
    }
}

static void focusAccountField(AccountField field) {
    g_accountField = field;
    g_panelField = field == AccountField::NoField ? PanelField::NoField : PanelField::Account;
    g_addressFocused = false;
}

// The bytes of `text` before each of its characters, and its end
static std::vector<size_t> characterStarts(const std::string& text) {
    std::vector<size_t> at;
    for (size_t i = 0; i < text.size(); ++i) if (((unsigned char)text[i] & 0xC0) != 0x80) at.push_back(i);
    at.push_back(text.size());
    return at;
}

static void accountTextField(float x, float y, float w, AccountField field, const std::string& placeholder) {
    const float h = 32, size = 13.0f, inner = w - 22;
    const bool secret = field != AccountField::Name;
    const bool focused = g_panelField == PanelField::Account && g_accountField == field;
    const auto& edit = g_accountTexts[field];
    const std::vector<size_t> starts = characterStarts(edit.text());
    // Drawn as typed, or as one dot for every character
    auto widthTo = [&, secret](size_t byte) {
        if (!secret) return textWidth(edit.text().substr(0, byte), size);
        size_t n = std::lower_bound(starts.begin(), starts.end(), byte) - starts.begin();
        return textWidth("\u2022", size) * (float)n;
    };
    const float caretX = widthTo(edit.caret());
    const float scroll = focused ? std::max(0.0f, caretX - inner) : 0;

    chromeButton(x, y, w, h, [=]() {
        focusAccountField(field);
        // The caret goes to the nearest gap between characters
        auto& edited = g_accountTexts[field];
        const auto gaps = characterStarts(edited.text());
        float target = g_mouseX - (x + 11) + scroll, best = 1e9f;
        size_t to = 0;
        for (size_t i = 0; i < gaps.size(); ++i) {
            float at = secret ? textWidth("\u2022", size) * (float)i : textWidth(edited.text().substr(0, gaps[i]), size);
            if (std::abs(at - target) < best) { best = std::abs(at - target); to = gaps[i]; }
        }
        edited.moveCaretTo(to);
    });
    gfx::rrect(x, y, w, h, 7, PanelColor::field);
    Glass::outline(x, y, w, h, 7, focused ? PanelColor::accent : PanelColor::border, 255, focused ? 1.5f : 1);
    if (edit.text().empty()) {
        text(fitText(placeholder, inner, 12.0f), x + 11, y + 21, PanelColor::faint, 12.0f);
    }
    g_nxGpu.pushClip(NXRender::Rect(x + 9, y + 2, w - 18, h - 4));
    if (focused && edit.hasSelection()) {
        float from = widthTo(edit.selectionStart()), to = widthTo(edit.selectionEnd());
        gfx::rect(x + 11 + from - scroll, y + 7, to - from, 18, 0xD9CBFB);
    }
    std::string shown = edit.text();
    if (secret) {
        shown.clear();
        for (size_t i = 0; i + 1 < starts.size(); ++i) shown += "\u2022";
    }
    text(shown, x + 11 - scroll, y + 21, PanelColor::text, size);
    if (focused && (g_cursorBlink++ / 30) % 2 == 0) gfx::rect(x + 11 + caretX - scroll, y + 8, 1.5f, 16, PanelColor::text);
    g_nxGpu.popClip();
}

// ---------------------------------------------------------------------------
// Forms
// ---------------------------------------------------------------------------

enum class AccountForm { NoForm, Create, ChangeSecret, NewRecoveryKey, ShowRecoveryKey };
static AccountForm g_accountForm = AccountForm::NoForm;
static bool g_formPin = false;               // PIN chosen instead of a passphrase
static std::optional<bool> g_pinAvailable;   // unknown until the key store answered
static std::future<bool> g_pinProbe;
static std::string g_accountError;
static std::string g_shownRecoveryKey;
static LA::Info g_createdAccount;            // to open once its recovery key was seen
static std::string g_confirmErase;           // the account whose "Erase" was pressed once

struct CreatedAccount { AccountStatus status; LA::Info info; std::string recoveryKey; };
static std::future<CreatedAccount> g_creating;

static bool accountFormOpen() { return g_accountForm != AccountForm::NoForm; }

static std::vector<LA::Info> g_accountList;   // as of g_accountListAt
static double g_accountListAt = -1e9;
static const std::vector<LA::Info>& accountList() {
    if (steadyMs() - g_accountListAt > 1000) {   // other windows change it too
        g_accountListAt = steadyMs();
        g_accountList = g_accountStore->all();
    }
    return g_accountList;
}

static void closeAccountForm() {
    clearAccountFields();
    ZepraBrowser::Vault::wipe(g_shownRecoveryKey);
    g_accountForm = AccountForm::NoForm;
    g_accountError.clear();
    g_confirmErase.clear();
    if (g_panelField == PanelField::Account) focusAccountField(AccountField::NoField);
}

// What was typed goes with the panel; a recovery key nobody has confirmed stays
static void accountPanelClosed() {
    if (g_accountForm != AccountForm::ShowRecoveryKey) closeAccountForm();
}

static void openAccountForm(AccountForm form) {
    closeAccountForm();
    g_accountForm = form;
    g_formPin = false;
    if (!g_pinAvailable && !g_pinProbe.valid()) {
        g_pinProbe = std::async(std::launch::async, [store = *g_accountStore]() { return store.canUsePin(); });
    }
    focusAccountField(form == AccountForm::Create ? AccountField::Name : AccountField::Current);
}

static std::string accountErrorText(AccountStatus status) {
    switch (status) {
        case AccountStatus::Ok: return "";
        case AccountStatus::WrongSecret: return "That is not right. Try again.";
        case AccountStatus::Damaged: return "This account's password file is damaged and was not opened. Nothing was changed.";
        case AccountStatus::Unsupported: return "This account was made by a newer version of Zepra.";
        case AccountStatus::NotFound: return "This account's password file is missing.";
        case AccountStatus::WeakSecret:
            return g_formPin ? "The PIN needs at least 6 characters." : "The passphrase needs at least 12 characters.";
        case AccountStatus::IoError:
            return "Could not read or save. If you use a PIN, this computer's key store must be running: "
                   "your recovery key works without it.";
        default: return "Something went wrong. Nothing was changed.";
    }
}

static bool accountBusy() {
    return g_creating.valid() || (g_accountSession && g_accountSession->phase() == LA::Session::Phase::Working);
}

static void submitAccountForm() {
    if (accountBusy()) return;
    g_accountError.clear();
    if (accountLocked()) {
        if (!accountText(AccountField::Unlock).empty()) g_accountSession->unlock(accountText(AccountField::Unlock));
        return;
    }
    const UnlockKind kind = g_formPin ? UnlockKind::Pin : UnlockKind::Passphrase;
    if (g_accountForm == AccountForm::Create || g_accountForm == AccountForm::ChangeSecret) {
        const size_t least = g_formPin ? ZepraBrowser::Vault::kMinPin : ZepraBrowser::Vault::kMinPassphrase;
        if (accountText(AccountField::Secret).size() < least) {
            g_accountError = accountErrorText(AccountStatus::WeakSecret);
            return;
        }
        if (accountText(AccountField::Secret) != accountText(AccountField::Repeat)) {
            g_accountError = g_formPin ? "The two PINs differ." : "The two passphrases differ.";
            return;
        }
    }
    if (g_accountForm == AccountForm::Create) {
        g_creating = std::async(std::launch::async, [store = *g_accountStore, name = accountText(AccountField::Name), kind,
                                                     secret = accountText(AccountField::Secret)]() mutable {
            CreatedAccount made;
            made.status = store.createLocal(name, kind, secret, made.info, made.recoveryKey);
            ZepraBrowser::Vault::wipe(secret);
            return made;
        });
    } else if (g_accountForm == AccountForm::ChangeSecret) {
        g_accountSession->changeSecret(accountText(AccountField::Current), kind, accountText(AccountField::Secret));
    } else if (g_accountForm == AccountForm::NewRecoveryKey) {
        g_accountSession->newRecoveryKey(accountText(AccountField::Current));
    }
}

static void showRecoveryKey(std::string key) {
    closeAccountForm();
    g_shownRecoveryKey = std::move(key);
    g_accountForm = AccountForm::ShowRecoveryKey;
}

static std::vector<AccountField> accountFormFields() {
    if (accountLocked()) return {AccountField::Unlock};
    switch (g_accountForm) {
        case AccountForm::Create: return {AccountField::Name, AccountField::Secret, AccountField::Repeat};
        case AccountForm::ChangeSecret: return {AccountField::Current, AccountField::Secret, AccountField::Repeat};
        case AccountForm::NewRecoveryKey: return {AccountField::Current};
        default: return {};
    }
}

/// A key for the focused account field; true when it was used
static bool handleAccountKey(NXRender::KeyCode key, const std::string& typed, bool ctrl, bool shift) {
    using Result = ZepraBrowser::DevTools::TextField::Result;
    if (g_accountField == AccountField::NoField) return false;
    auto& field = g_accountTexts[g_accountField];
    const bool secret = g_accountField != AccountField::Name;
    if (key == NXRender::KeyCode::Unknown) {   // text without a key (IME)
        field.insert(typed);
        return true;
    }
    if (secret && ctrl && key == NXRender::KeyCode::Left) { key = NXRender::KeyCode::Home; ctrl = false; }     // word ends
    if (secret && ctrl && key == NXRender::KeyCode::Right) { key = NXRender::KeyCode::End; ctrl = false; }     // stay secret
    const auto before = field;
    switch (field.onKey(key, typed, ctrl, shift)) {
        case Result::Ignored: return false;
        case Result::Commit: submitAccountForm(); return true;
        case Result::Cancel:
            if (accountLocked()) clearAccountField(AccountField::Unlock);
            else closeAccountForm();
            return true;
        case Result::Next:
        case Result::Previous: {
            auto fields = accountFormFields();
            auto at = std::find(fields.begin(), fields.end(), g_accountField);
            if (at == fields.end()) return true;
            size_t i = at - fields.begin(), n = fields.size();
            focusAccountField(fields[(i + (shift ? n - 1 : 1)) % n]);
            return true;
        }
        case Result::Copy:   // a secret never goes to the clipboard
            if (!secret && field.hasSelection()) ZepraBrowser::Clipboard::instance().copy(field.selectedText());
            return true;
        case Result::Cut:
            if (secret) field = before;
            else if (!field.lastCut().empty()) ZepraBrowser::Clipboard::instance().copy(field.lastCut());
            return true;
        case Result::Paste: {
            std::string pasted = ZepraBrowser::Clipboard::instance().paste();
            pasted.erase(std::remove_if(pasted.begin(), pasted.end(), [](char c) { return c == '\n' || c == '\r'; }), pasted.end());
            field.insert(pasted);
            ZepraBrowser::Vault::wipe(pasted);
            return true;
        }
        default: return true;
    }
}

// ---------------------------------------------------------------------------
// The panel
// ---------------------------------------------------------------------------

// Text wrapped at spaces; returns its height
static float accountParagraph(float x, float y, float w, const std::string& words, uint32_t color) {
    std::istringstream in(words);
    std::string word, row;
    float y0 = y;
    auto flush = [&]() { text(row, x, y + 12, color, 12.0f); y += 18; };
    while (in >> word) {
        std::string longer = row.empty() ? word : row + " " + word;
        if (!row.empty() && textWidth(longer, 12.0f) > w) { flush(); longer = word; }
        row = longer;
    }
    if (!row.empty()) flush();
    return y - y0;
}

static uint32_t accountColor(LA::Kind kind) {
    return kind == LA::Kind::Main ? PanelColor::accent : kind == LA::Kind::Local ? 0x0E9F6E : 0x8A8090;
}

static const char* accountKindText(LA::Kind kind) {
    switch (kind) {
        case LA::Kind::Main: return "Ketivee sign-in";
        case LA::Kind::Local: return "Local, on this computer only";
        default: return "Open to anyone using this computer";
    }
}

static void accountBadge(float cx, float cy, float r, const LA::Info& account) {
    gfx::circle(cx, cy, r, accountColor(account.kind));
    std::string letter = account.name.substr(0, characterStarts(account.name).size() > 1 ? characterStarts(account.name)[1] : 1);
    if (letter.size() == 1) letter[0] = (char)std::toupper((unsigned char)letter[0]);
    float size = r * 0.85f;
    text(letter, cx - textWidth(letter, size) / 2, cy + size * 0.35f, 0xFFFFFF, size);
}

// PIN or passphrase, where this computer can guard a PIN
static float drawSecretChoice(float x, float y, float w) {
    if (!g_pinAvailable.value_or(false)) return 0;
    float bx = x;
    bx += panelTextButton(bx, y, "Passphrase", []() { g_formPin = false; focusAccountField(AccountField::Secret); }, !g_formPin) + 8;
    panelTextButton(bx, y, "PIN", []() { g_formPin = true; focusAccountField(AccountField::Secret); }, g_formPin);
    (void)w;
    return 36;
}

static float drawAccountForm(float x, float y, float w) {
    float y0 = y;
    auto paragraph = [&](const std::string& words, uint32_t color) { y += accountParagraph(x, y, w, words, color); };
    auto field = [&](AccountField f, const std::string& placeholder) { accountTextField(x, y, w, f, placeholder); y += 40; };

    if (g_accountForm == AccountForm::ShowRecoveryKey) {
        panelSectionLabel(x, y, "RECOVERY KEY");
        y += 24;
        paragraph("Write this down and keep it somewhere safe. It opens this account if you forget your PIN or passphrase. "
                  "It is shown only now, and nobody can make it again for you, Ketivee included.", PanelColor::text);
        y += 6;
        gfx::rrect(x, y, w, 58, 8, PanelColor::accentSoft);
        // Nine groups of four, on two lines
        std::string first = g_shownRecoveryKey.substr(0, 24), second = g_shownRecoveryKey.size() > 25 ? g_shownRecoveryKey.substr(25) : "";
        text(first, x + 14, y + 24, PanelColor::text, 15.0f);
        text(second, x + 14, y + 45, PanelColor::text, 15.0f);
        y += 70;
        float bx = x + panelTextButton(x, y, "I have saved it", []() {
            LA::Info made = g_createdAccount;
            g_createdAccount = {};
            closeAccountForm();
            if (made.kind == LA::Kind::Local) openAccountWindow(made);
        }, true) + 8;
        panelTextButton(bx, y, "Copy", []() {
            ZepraBrowser::Clipboard::instance().copy(g_shownRecoveryKey);
            showNotice("Recovery key copied");
        });
        return y + 40 - y0;
    }

    const std::string what = g_formPin ? "PIN" : "passphrase";
    if (g_accountForm == AccountForm::Create) {
        panelSectionLabel(x, y, "NEW LOCAL ACCOUNT");
        y += 24;
        paragraph("Ketivee gets no name or email from it. Websites still see your internet address.", PanelColor::sub);
        y += 6;
        field(AccountField::Name, "Name, for example Home");
        y += drawSecretChoice(x, y, w);
        field(AccountField::Secret, g_formPin ? "PIN, 6 characters or more" : "Passphrase, 12 characters or more");
        field(AccountField::Repeat, "The same " + what + " again");
        paragraph("Its password vault is encrypted. Its history, bookmarks and settings are not: they are ordinary "
                  "files on this computer.", PanelColor::faint);
    } else {
        const bool change = g_accountForm == AccountForm::ChangeSecret;
        panelSectionLabel(x, y, change ? "CHANGE PIN OR PASSPHRASE" : "NEW RECOVERY KEY");
        y += 24;
        if (!change) {
            paragraph("The old recovery key stops working.", PanelColor::sub);
            y += 6;
        }
        field(AccountField::Current, "Current PIN, passphrase or recovery key");
        if (change) {
            y += drawSecretChoice(x, y, w);
            field(AccountField::Secret, g_formPin ? "New PIN, 6 characters or more" : "New passphrase, 12 characters or more");
            field(AccountField::Repeat, "The same " + what + " again");
        }
    }
    y += 6;
    if (!g_accountError.empty()) {
        paragraph(g_accountError, PanelColor::danger);
        y += 6;
    }
    if (accountBusy()) {
        text("One moment...", x, y + 17, PanelColor::sub, 12.0f);
        return y + 40 - y0;
    }
    const char* label = g_accountForm == AccountForm::Create ? "Create account"
                        : g_accountForm == AccountForm::ChangeSecret ? "Change" : "Make a new key";
    float bx = x + panelTextButton(x, y, label, []() { submitAccountForm(); }, true) + 8;
    panelTextButton(bx, y, "Cancel", []() { closeAccountForm(); });
    return y + 40 - y0;
}

static void lockAccount();

static void eraseGuestAndClose() {
    if (!g_accountStore->requestErase(currentAccount().id)) {
        showNotice("Could not erase Guest");
        return;
    }
    g_eraseAccountOnQuit = true;
    NXRender::requestQuit();
}

// This window's account when it is not Main (Main shows the Ketivee sign-in)
static float drawOwnAccount(float x, float y, float w) {
    float y0 = y;
    const LA::Info& own = currentAccount();
    accountBadge(x + 24, y + 26, 24, own);
    text(fitText(own.name, w - 62, 14.0f), x + 62, y + 22, PanelColor::text, 14.0f);
    text(fitText(accountKindText(own.kind), w - 62, 11.0f), x + 62, y + 42, PanelColor::sub, 11.0f);
    y += 66;
    if (own.kind == LA::Kind::Local) {
        float bx = x + panelTextButton(x, y, "Lock now", []() { lockAccount(); }, true) + 8;
        panelTextButton(bx, y, "Change PIN or passphrase", []() { openAccountForm(AccountForm::ChangeSecret); });
        y += 34;
        panelTextButton(x, y, "New recovery key", []() { openAccountForm(AccountForm::NewRecoveryKey); });
        y += 38;
        y += accountParagraph(x, y, w, "Locks by itself after 15 minutes without use, unless a video or sound is playing.",
                              PanelColor::faint);
    } else {
        y += accountParagraph(x, y, w, "Anyone using this computer can open Guest and see what is kept in it.", PanelColor::sub);
        if (!g_accountSession->secureKeys()) {
            y += accountParagraph(x, y, w, "This computer has no key store, so Guest's password vault is only lightly protected: "
                                           "its key lies in a file beside it.", PanelColor::danger);
        }
        y += 6;
        if (g_confirmErase == own.id) {
            y += accountParagraph(x, y, w, "This deletes Guest's history, bookmarks, settings and passwords for good, and closes "
                                           "this window. Downloaded files stay.", PanelColor::text) + 6;
            float bx = x + panelTextButton(x, y, "Erase and close", []() { eraseGuestAndClose(); }, false, true) + 8;
            panelTextButton(bx, y, "Cancel", []() { g_confirmErase.clear(); });
        } else {
            panelTextButton(x, y, "Erase everything in Guest", [id = own.id]() { g_confirmErase = id; }, false, true);
        }
        y += 34;
    }
    return y - y0;
}

// The other accounts, and how to add one
static float drawAccountList(float x, float y, float w) {
    float y0 = y;
    y += 14;
    panelSectionLabel(x, y, "OTHER ACCOUNTS ON THIS COMPUTER");
    y += 22;
    bool hasGuest = currentAccount().kind == LA::Kind::Guest;
    for (const LA::Info& account : std::vector<LA::Info>(accountList())) {
        hasGuest = hasGuest || account.kind == LA::Kind::Guest;
        if (account.id == currentAccount().id) continue;
        bool over = chromeButton(x - 6, y, w + 12, 46, [account]() { openAccountWindow(account); });
        if (over) gfx::rrect(x - 6, y, w + 12, 46, 8, PanelColor::hover);
        accountBadge(x + 14, y + 23, 13, account);
        const bool erasable = account.kind != LA::Kind::Main;
        text(fitText(account.name, w - 100, 13.0f), x + 38, y + 20, PanelColor::text, 13.0f);
        text(fitText(accountKindText(account.kind), w - 100, 11.0f), x + 38, y + 36, PanelColor::sub, 11.0f);
        if (erasable) {
            panelTextButton(x + w - textWidth("Erase", 12.0f) - 20, y + 10, "Erase", [id = account.id]() { g_confirmErase = id; },
                            false, true);
        }
        y += 48;
        if (erasable && g_confirmErase == account.id) {
            y += accountParagraph(x, y, w, "Erase " + account.name + "? Its history, bookmarks, settings and passwords are deleted "
                                           "for good. Downloaded files stay.", PanelColor::text) + 6;
            float bx = x + panelTextButton(x, y, "Erase for good", [account]() {
                g_confirmErase.clear();
                g_accountListAt = -1e9;
                if (g_accountStore->inUse(account.id)) showNotice("Close " + account.name + "'s window first");
                else if (g_accountStore->erase(account.id)) showNotice(account.name + " was erased");
                else showNotice("Could not erase all of " + account.name);
            }, false, true) + 8;
            panelTextButton(bx, y, "Cancel", []() { g_confirmErase.clear(); });
            y += 38;
        }
    }
    y += 6;
    float bx = x + panelTextButton(x, y, "New local account", []() { openAccountForm(AccountForm::Create); }) + 8;
    if (!hasGuest) panelTextButton(bx, y, "Open Guest", []() { openGuestWindow(); });
    y += 36;
    y += accountParagraph(x, y, w, "Each account opens in its own window and keeps its own history, bookmarks, cookies and passwords.",
                          PanelColor::faint);
    return y - y0;
}

// ---------------------------------------------------------------------------
// Locking
// ---------------------------------------------------------------------------

static std::vector<nxmedia::MediaElement*> openMedia() {
    std::vector<nxmedia::MediaElement*> out;
    auto add = [&](const auto& scripts) {
        if (!scripts || !scripts->media()) return;
        for (const auto& entry : scripts->media()->elements()) if (entry.media) out.push_back(entry.media);
    };
    add(g_scriptContext);
    for (const Tab& tab : g_tabs) add(tab.scriptContext);
    return out;
}

static void dropPagePress();

// The window hides everything of the account, and its vault closes
static void lockAccount() {
    if (currentAccount().kind != LA::Kind::Local || g_accountSession->locked()) return;
    g_mediaControls.leaveFullscreen();
    g_mediaControls.closeAllPip(ZepraBrowser::Media::Controls::PipClose::Pause);
    for (auto* media : openMedia()) if (!media->paused()) media->pause();
    closePanel();
    closeAccountForm();
    g_selectPopup.close();
    g_contextMenu.hide();
    g_mouseDown = false;
    g_selPressed = false;
    dropPagePress();
    g_accountSession->lock();
    lockRemotePages();
    focusAccountField(AccountField::Unlock);
}

// Wall clock: time asleep counts too
static auto g_accountUsedAt = std::chrono::system_clock::now();
static std::chrono::seconds accountIdleLimit() {
    // ZEPRA_LOCK_AFTER_SECONDS: for tests of the lock. It can only make it sooner
    static const long asked = []() {
        const char* env = std::getenv("ZEPRA_LOCK_AFTER_SECONDS");
        return env ? std::atol(env) : 0L;
    }();
    return std::chrono::seconds(asked > 0 && asked < 900 ? asked : 900);
}

static void lockWhenIdle() {
    if (currentAccount().kind != LA::Kind::Local || g_accountSession->locked()) return;
    if (std::chrono::system_clock::now() - g_accountUsedAt < accountIdleLimit()) return;
    for (auto* media : openMedia()) {
        if (!media->paused() && !media->ended()) return;
    }
    lockAccount();
}

/// Before anything looks at an event: a window left alone locks first
static void noteAccountUse() {
    if (!g_accountSession) return;
    lockWhenIdle();
    g_accountUsedAt = std::chrono::system_clock::now();
}

/// Every frame: takes in finished work and locks when idle
static void accountsTick() {
    if (!g_accountSession) return;
    if (g_pinProbe.valid() && g_pinProbe.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        g_pinAvailable = g_pinProbe.get();
    }
    if (g_creating.valid() && g_creating.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        CreatedAccount made = g_creating.get();
        g_accountListAt = -1e9;
        if (made.status == AccountStatus::Ok) {
            g_createdAccount = made.info;
            showRecoveryKey(std::move(made.recoveryKey));
            if (!accountLocked()) {
                g_leftSidebarVisible = true;   // the key is shown once: the panel must be there
                g_activeSidebarPanel = SidebarPanel::Account;
            }
        } else {
            g_accountError = accountErrorText(made.status);
        }
    }
    const bool wasLocked = accountLocked();
    if (auto status = g_accountSession->poll()) {
        std::string key = g_accountSession->takeRecoveryKey();
        if (*status != AccountStatus::Ok) {
            g_accountError = accountErrorText(*status);
            if (wasLocked) clearAccountField(AccountField::Unlock);
        } else if (wasLocked) {
            closeAccountForm();
            g_accountUsedAt = std::chrono::system_clock::now();
            if (std::string url = std::exchange(g_openAfterUnlock, ""); !url.empty()) onNavigate(url);
        } else if (!key.empty()) {
            showRecoveryKey(std::move(key));
            g_activeSidebarPanel = SidebarPanel::Account;
            g_leftSidebarVisible = true;
        } else if (g_accountForm != AccountForm::NoForm) {
            closeAccountForm();
            showNotice("Changed");
        }
        ZepraBrowser::Vault::wipe(key);
    }
    lockWhenIdle();
}

static void renderLockScreen() {
    const LA::Info& own = currentAccount();
    if (g_panelField != PanelField::Account) focusAccountField(AccountField::Unlock);
    gfx::gradient(0, 0, (float)g_width, (float)g_height, 0xD4A5B5, 0xB79CC9);
    beginChromeFrame();
    const float w = 340, inner = w - 48;
    std::vector<LA::Info> others;
    for (const LA::Info& account : accountList()) if (account.id != own.id && others.size() < 5) others.push_back(account);
    const float h = 300 + (float)others.size() * 40;
    const float x = ((float)g_width - w) / 2, cx = x + 24;
    float y = std::max(12.0f, ((float)g_height - h) / 2);
    gfx::rrect(x + 3, y + 5, w, h, 16, 0x000000, 28);
    gfx::rrect(x, y, w, h, 16, PanelColor::bg);
    accountBadge(x + w / 2, y + 52, 26, own);
    std::string name = fitText(own.name, inner, 17.0f);
    text(name, x + w / 2 - textWidth(name, 17.0f) / 2, y + 104, PanelColor::text, 17.0f);
    y += 124;
    accountTextField(cx, y, inner, AccountField::Unlock, "PIN, passphrase or recovery key");
    y += 42;
    if (g_accountSession->phase() == LA::Session::Phase::Working) {
        text("One moment...", cx, y + 17, PanelColor::sub, 12.0f);
    } else {
        panelTextButton(cx, y, "Unlock", []() { submitAccountForm(); }, true);
    }
    y += 34;
    if (!g_accountError.empty()) accountParagraph(cx, y, inner, g_accountError, PanelColor::danger);
    y += 60;
    panelSectionLabel(cx, y, "OPEN ANOTHER ACCOUNT");
    y += 20;
    for (const LA::Info& account : others) {
        bool over = chromeButton(cx - 6, y, inner + 12, 38, [account]() {
            // A window that never showed its account makes way; one that did keeps its tabs
            if (openAccountWindow(account) && !g_accountSession->everOpened()) NXRender::requestQuit();
        });
        if (over) gfx::rrect(cx - 6, y, inner + 12, 38, 8, PanelColor::hover);
        accountBadge(cx + 12, y + 19, 11, account);
        text(fitText(account.name, inner - 40, 13.0f), cx + 34, y + 24, PanelColor::text, 13.0f);
        y += 40;
    }
    renderNotice();
    endChromeFrame();
    gfx::present();
    NXRender::setCursor(g_uiHoverHand ? NXRender::CursorType::Hand : NXRender::CursorType::Arrow);
    g_uiHoverHand = false;
}

/// Input while locked: only the lock screen gets it
static void lockScreenEvent(const NXRender::Event& event) {
    if (event.isMouse()) {
        g_mouseX = event.mouse.x;
        g_mouseY = event.mouse.y;
        if (event.type == NXRender::EventType::MouseDown && event.mouse.button == NXRender::MouseButton::Left) {
            handleChromeClick(g_mouseX, g_mouseY);
        }
    } else if (event.type == NXRender::EventType::TextInput) {
        if (!event.textInput.empty() && !accountBusy()) handleAccountKey(NXRender::KeyCode::Unknown, event.textInput, false, false);
    } else if (event.type == NXRender::EventType::KeyDown) {
        auto key = (NXRender::KeyCode)event.key.key;
        if (event.key.modifiers.ctrl && key == NXRender::KeyCode::Q) NXRender::requestQuit();
        else if (!accountBusy()) handleAccountKey(key, event.textInput, event.key.modifiers.ctrl, event.key.modifiers.shift);
    }
}
