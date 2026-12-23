# Zepra accounts: Online, Local, Guest, and private password sync

Status: steps 1 and 2 are built: the vault (`source/vault`) and Local and Guest accounts
(`source/integration/local_accounts.*`, `UI/browser/accounts_ui.hpp`). Web pages cannot save passwords in it yet (step 3).

## What the owner asked for

1. **Online account**: Ketivee sign-in (our own OAuth); opens every Ketivee service.
2. **Local account**: use search and services without the server learning who you are; passwords encrypted for this device only.
3. **Guest**: no sign-in. Passwords are still encrypted on disk, but anyone at the computer can open Guest.
4. **Phone link and sync**: passwords reach another device only after a device you already use approves it. The server stores data it cannot read, under a random ID.

## The three accounts

| | Online | Local | Guest |
| :-- | :-- | :-- | :-- |
| Sign-in | Ketivee page in a tab (OAuth + PKCE) | PIN or passphrase, on this device | None |
| Ketivee knows who you are | Yes | No account, no name, no email | No |
| Search | Yes | Yes | Yes |
| Mail, Drive, Calendar and others | Yes | No: they need an account to belong to | No |
| Saved passwords | Encrypted, locked | Encrypted, locked | Encrypted, **not locked** |
| Password sync | Optional | Optional | No |
| Who can open it | You | You | Anyone using this computer |

Each account has its own folder: cookies, history, bookmarks, permissions and passwords never mix. The present profile
becomes the first account, with nothing lost. Guest shows "Anyone using this computer can use passwords saved here"
before the first save, and has one button to erase everything.

## What we can and cannot promise

We can promise:

- Ketivee's server cannot read saved passwords, usernames or site names. It never holds a key.
- A stolen copy of the server's database gives no passwords.
- A Local account sends no name, email or account ID.

We must not promise:

- **"The server cannot see who you are" while connecting directly.** Every server sees the IP address. A proxy on the
  user's own computer does not change that. Hiding it takes a relay run by a different company than the one running
  the service (Oblivious HTTP, RFC 9458): the relay sees the address but not the request, the service the reverse. If
  Ketivee runs both, Ketivee could join the two.
- **Safety on an infected or unlocked computer.** Malware running as the user can read what the user can read.
- **Recovery.** If every device and the recovery key are lost, the passwords are gone. We cannot reset them. That is the
  price of us not being able to read them.

## Password vault

The existing vault (`source/zepraScript/browser/secure_storage.cpp`, `password_vault.cpp`) must not be used for this:

- Its header says AES-256-GCM and Argon2id. The code is a home-made cipher built on HMAC, and PBKDF2.
- Its random numbers, salts and generated passwords come from `mt19937_64`, which is not a secure generator.
- `unlock()` accepts any password; a wrong one is only noticed because the entries then read as empty.
- Site names are stored in plain text, and a password containing `"` is cut off when it is read back.

I found no way to reach it in today's browser, so there should be no user data to move. The new vault in `source/vault`
replaces it; remove the old one when step 2 lands:

- One random 256-bit **vault key** per account. Entries are sealed with AES-256-GCM from OpenSSL, with site and username
  inside the sealed part. All random bytes come from the system.
- The vault key is never stored bare. It is wrapped separately by:
  - the PIN or passphrase, through scrypt (OpenSSL has it on every platform we ship);
  - the system key store. A short PIN is only offered where this exists, because a PIN alone can be guessed by someone
    who copies the file. **Built for Linux** (Secret Service, loaded at run time); Keychain and DPAPI are still to do;
  - a recovery key shown once.
- Guest: wrapped by the system key store only. Where there is none, the key is a file only the user can read, and the
  browser says that this protects much less.
- A passphrase needs 12 characters, a PIN 6. One try costs 128 MB of memory and about 0.2 s on the development machine.
- Every change is made to what the file holds at that moment, under a lock, so two browser windows lose nothing.
- A Local account locks after 15 minutes without use, unless a video or sound plays. Still to do: when the screen locks.
  Nothing secret goes to a log.
- Not covered: putting back an older copy of the file goes unnoticed on one device (sync will notice it).

## Linking a phone or another computer

1. The new device makes its own key pair and shows a QR code with the public key and a one-time secret.
2. A device that is already linked scans it. Both show the same six digits; the user checks them and approves.
3. The linked device encrypts the vault key to the new device's public key. The server only passes on the sealed message.
4. Until that approval the new device gets nothing, **even when it is signed in to the right Ketivee account**.

Removing a device makes a new vault key and re-encrypts everything for the devices that stay. The removed device keeps
what it had already seen, so the browser suggests changing important passwords.

## Sync server

It stores, and can see, only:

- a **random** sync ID. Not a hash of the email or username: those can be guessed and checked;
- device public keys, which sign every request, so knowing an ID is not enough to read or replace its data;
- encrypted records, padded to fixed sizes, with version numbers;
- unavoidably, IP addresses, times and how much data there is. Keep no IP log tied to the ID.

The sync ID is not stored with the Ketivee account, and sync requests carry no account token. Clients refuse a version
older than the last one they saw, so the server cannot quietly bring back old data.

## Where things stand

- **Online sign-in is being built now** in another session (worktree `busy-kirch-688b42`; server side in the Oauth2
  worktree `zepra-signin`). It uses the system described here: PKCE, no secret in the browser, password typed only on
  Ketivee's page. Do not build it twice.
- `https://auth.ketivee.com` answers. Its discovery document points every address at `accounts.ketivee.com`, which has
  no DNS record: apps that configure themselves from it cannot sign in. Add the record or correct the issuer.
- The older `ZepraAuthManager` posts the password itself and has certificate checks **off** (`verify_ssl = false`).
  I found nothing that starts it. Delete it, with the sign-in dialogs that depend on its design, once Online lands.
- Zepra has no phone app that I found. Linking a phone needs one; two computers can be linked first.

## Order of work

1. **Vault**: done. `test/vault_tests.cpp`, and `tools/vault/test-key-store.sh` for the system key store. Left: Keychain
   and DPAPI.
2. **Accounts**: done, Linux checked on screen. How it works:
   - Every account has a folder (`accounts/<random id>` in the profile folder) and a **window and process of its own**, so
     nothing in memory is shared. Cookies are only kept in memory, so replacing the window would also sign people out.
   - The old profile stays where it was, as the Main account, with the Ketivee sign-in. It cannot be erased.
   - The next start opens the account opened last. `--account=<id>` opens another.
   - While a Local account is locked nothing is loaded, run or shown, and its videos pause.
   - Only the vault is encrypted. History, bookmarks and settings are ordinary files, and the browser says so.
   - Local and Guest never contact the account service and do not show the Ketivee apps.
   - Not done: a limit on PIN tries (each takes about 0.2 s), and more than one Ketivee sign-in.
3. **Save and fill passwords** on web pages, only on the exact site they were saved for and over HTTPS.
4. **Sync service and linking** between computers.
5. **Phone app**, then the relay for Local accounts.

An outside security review comes before step 4 goes to users, and before any public claim that "nobody can see your data".

## Choices made here that the owner may want to change

- Guest keeps its data until erased, as asked. Other browsers erase Guest data when it closes.
- Mail, Drive and similar need an Online account.
- Local accounts say plainly that the IP address is visible until a relay run by another company exists.
