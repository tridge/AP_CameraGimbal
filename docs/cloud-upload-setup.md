# Setting up cloud upload

The camera can copy its photos and recordings to **your own Google Drive or
Dropbox**. Nothing goes through anyone else's server: the camera sends the files
straight to the service, with a key that only your account can give it.

- [Google Drive](#google-drive): sign in from the camera's web page. It takes a
  minute and needs nothing else.
- [Dropbox](#dropbox): you make a small "app" in your own Dropbox account and get
  a key for it with rclone. It takes about 10 minutes, once.

Then finish with [Set it up on the camera](#set-it-up-on-the-camera).

> Google and Dropbox change their web pages from time to time. If a button is
> named a little differently from the one below, look for the closest match. The
> steps and the names of the things you create stay the same.

## Which cameras

Cloud upload is built into the Raspberry Pi, SIYI A8 mini, SIYI ZR10, SIYI ZT30, SIYI MT11
and XFRobot Z1-Mini firmware. The set-up below is the same on all of them.

| Camera | Tested on the camera | Credentials and remembered files | CA certificates |
|---|---|---|---|
| Raspberry Pi | yes | `/etc/ap_cameragimbal` | `/usr/local/share/ap_cameragimbal/ca-certificates.pem` |
| A8 mini | not yet | `/config/camera-app` | in the package (`/customer/camera-app`) |
| Z1-Mini | not yet | `/opt/ap_cameragimbal` | built into the program |
| ZR10 | not yet | the settings folder on the SD card | in the package (on the SD card) |
| MT11 | not yet | `/app` | in the package (`/app`) |
| ZT30 | not yet | `/customer/camera-app` | built into the program |

The simulators (`make sitl`) can upload too, so the set-up can be tried without a camera. They keep the credentials
in the simulator's `app` folder (`rclone.conf`, under `build/<camera>-sitl/runtime`) and trust this computer's own
CA certificates.

## Before you start

You need:

- the camera running and reachable from your computer. Its web page is at
  `http://<camera address>:8080/` (for example `http://192.168.144.20:8080/`),
  and you sign in as `admin`;
- **the camera connected to the internet**, as it is for uploading, and its clock
  set (it is set from the flight controller or the network);
- a phone or computer with a web browser and internet access. It does not have to
  be the one showing the camera's page.

For **Dropbox** you also need **rclone** on a computer. The camera does not use
rclone. You run it once to get your key. Install it from <https://rclone.org/install/>
(Windows: `winget install Rclone.Rclone`, macOS: `brew install rclone`,
Linux: `sudo apt install rclone`). Check it works by running `rclone version`.

Two things that go wrong again and again with Dropbox, so read them now:

1. **Replace the capitals.** When these instructions show something like
   `"CLIENT_ID"` or `"APP_KEY"`, you must put your own value there. Typing the
   words themselves gives errors such as *"The OAuth client was not found"*.
2. **Treat the secret and the token like passwords.** Do not post them or commit
   them anywhere. If one leaks, remove access (see
   [Removing access](#removing-access)) and make a new one.

---

## Google Drive

1. Open the camera's web page and go to **Parameters**, then the **Cloud Upload**
   tab.
2. Set **Cloud service** to **Google Drive**.
3. Click **Sign in with Google**. The page shows an address
   (`https://www.google.com/device`) and a code such as `ABCD-EFGH`.
4. On any phone or computer, open that address, enter the code, and sign in with
   the Google account whose Drive you want to use.
5. Google asks whether **AP_CameraGimbal** may see, edit, create and delete only
   the Google Drive files it uses. Click **Allow** (or **Continue**).
6. Within a few seconds the camera's page says **Signed in to Google Drive**.

The code works for about 30 minutes. If it runs out, click **Sign in with Google**
again for a new one. **Cancel** forgets the code.

The camera can see only the files and folders it uploaded itself, nothing else in
your Drive. A consequence: a folder you made yourself in Drive, even one with the
same name, is not the camera's folder. The camera makes its own.

Now go to [Set it up on the camera](#set-it-up-on-the-camera) and carry on from
step 5.

---

## Dropbox

You will make: an **app** (an app key and an app secret) with the right
**permissions**, and a **token**. The camera is only allowed to use one folder,
`Apps/<your app name>`, in your Dropbox, and nothing else.

### 1. Create the app

1. Go to <https://www.dropbox.com/developers/apps> (the **App Console**) and sign
   in.
2. Click **Create app**.
3. Choose **Scoped access**.
4. Choose **App folder**.
5. Give it a name that no one else has used, for example
   `AP_CameraGimbal-yourname`, and click **Create app**.

<!-- screenshot: dropbox-01-create-app.png -->

### 2. Set the permissions (before you get the token)

Do this **before** step 4. A token only has the permissions the app had when the
token was made.

1. Open the **Permissions** tab.
2. Tick **`files.metadata.read`**.
3. Tick **`files.content.write`**.
4. Click **Submit** at the bottom of the page. Ticking the boxes alone does
   nothing until you Submit. Dropbox confirms that the scopes were updated.

<!-- screenshot: dropbox-02-permissions.png -->

If you change permissions later, you must get a new token (step 4).

### 3. Add the redirect address and copy the key

1. Open the **Settings** tab.
2. Under **OAuth 2**, find **Redirect URIs**, add `http://localhost:53682/` and
   click **Add**. rclone listens on this address to receive the sign-in.
3. Copy the **App key**, and click **Show** next to **App secret** and copy that
   too.

<!-- screenshot: dropbox-03-settings.png -->

### 4. Get your token with rclone

On your computer, run this with **your own app key and secret** in place of the
capitals, keeping the quote marks:

```sh
rclone authorize "dropbox" "APP_KEY" "APP_SECRET"
```

1. Open the link rclone prints (`http://127.0.0.1:53682/auth…`) if your browser
   does not open it.
2. Sign in to Dropbox and click **Allow**.
3. rclone prints a block like:

   ```
   Paste the following into your remote machine --->
   {"access_token":"sl.u.…","token_type":"bearer","refresh_token":"…","expiry":"…"}
   <---End paste
   ```

4. Copy the **single line** from `{` to `}`. This is your **token**. It must
   contain `refresh_token`.

Do not use the **Generate access token** button in the App Console. It makes a
token that stops working after a few hours.

Now go to [Set it up on the camera](#set-it-up-on-the-camera).

---

## Set it up on the camera

1. Open the camera's web page and go to **Parameters**, then the **Cloud Upload**
   tab.
2. Set **Cloud service** to Google Drive or Dropbox. The credentials for that
   service appear underneath.
3. Google Drive: sign in as in [Google Drive](#google-drive) above. Dropbox: fill
   in **App key**, **App secret** and **Token**.
4. Dropbox: click **Save credentials**. The line above the boxes changes to
   "Credentials saved". The secret and token are never shown again.
5. Set **Folder** to a name such as `AP_CameraGimbal`. The camera creates it. For
   Dropbox it is inside your app's folder.
6. Choose **What to upload** and **After uploading**. Leave **After uploading** on
   *keep* the first time, so nothing on the camera is deleted until you have
   checked the files arrived.
7. Set **Upload to cloud** to **Enabled**.
8. **Click Save settings** at the bottom of the page. Signing in and **Save
   credentials** store only the key. Cloud service, Folder and Upload to cloud are
   saved by **Save settings**.
9. Click **Upload now**.

**Messages to your ground station.** The camera also sends short text messages to
the GCS, at INFO severity: **Upload to Dropbox started (N files)** (or "Google Drive") when there are files
to upload, **Upload to Dropbox complete** when they are all done, and **Upload to
Dropbox failed** if it cannot upload (it keeps retrying, and says "complete" when it
succeeds). It
says nothing when there is nothing new to upload.

**It remembers what it has uploaded.** Once a file is uploaded and checked, the camera
remembers it (by name, size and modification time), so the next check looks only at new
or changed files and finishes at once, with no network use.

At the top of the tab the camera shows which cloud service it is using
("Cloud service in use: …") and what it is doing. It uploads while the camera is
recording, but not while the vehicle is **armed**. The file being recorded is
sent after the recording ends. **Upload now** starts at once, even while armed
or recording. It also waits until the camera's clock has been set.

**Where the files go**

- Google Drive: the folder you named, in **My Drive**, with `photos` and
  `recordings` inside it.
- Dropbox: **Apps**, then your app's name, then the folder you named, with `photos`
  and `recordings` inside it. The `Apps` folder is at the top level of your
  Dropbox.

---

## If something goes wrong

The camera shows the reason after **Last error** on the Cloud Upload tab.

| What you see | Why, and what to do |
|---|---|
| *Google refused the credentials: the token has expired or been revoked* | Access was removed in your Google account (or a key from an older set-up has expired). Click **Sign in with Google** again. |
| *The camera cannot reach Google* when signing in | The camera has no internet connection, or cannot look up names (check its DNS server or gateway). It needs the same connection to upload. |
| *The camera's clock is not set* when signing in | A secure connection needs the date. Set the time on the **Status** page, or wait for the flight controller to set it. |
| *Access was not allowed on Google's page* | Allow was not clicked. Click **Sign in with Google** for a new code and try again. |
| *This firmware was built without a Google client ID* | The firmware was built without ArduPilot's Google client (see [For developers](#for-developers)). Use an official build. |
| I made the folder in Drive myself and the camera made another one | The camera can see only what it created, so it makes its own folder. Move the files across, or delete your folder. |
| *The Dropbox app does not have the … permission* | Tick the named permission on the app's **Permissions** tab, click **Submit**, then run `rclone authorize` again and save the new token. |
| `rclone authorize` fails for Dropbox with a redirect error | Add `http://localhost:53682/` under **Redirect URIs** on the app's Settings tab. |
| Dropbox says the token is not valid or has no refresh token | You may have used **Generate access token**. Use `rclone authorize "dropbox"` instead. |
| The Cloud Upload page says the credentials were not saved | The token must be one line starting with `{` and containing both `access_token` and `refresh_token`. Copy the whole line from rclone. |
| I signed in (or saved the credentials) but nothing uploads | Signing in is not enough. Set **Cloud service** and **Upload to cloud** and click **Save settings**. Check that "Cloud service in use" names the service you want. |
| Status says *Waiting for the clock to be set* | The camera's date and time are not set yet. They come from the flight controller or the network. |
| Status says uploads are *disabled* with a reason | The reason says what is missing: the folder name, the credentials or the CA certificates file. |
| I cannot find the files in Dropbox | Look in **Apps**, then your app's name. They are not in the top level of your Dropbox. |
| I deleted the files in my Drive or Dropbox and they do not come back | The camera remembers what it uploaded and only sends new or changed files. To send everything again, change the **Folder** name (a new folder starts afresh), or delete the file `/etc/ap_cameragimbal/upload-cache-<service>.txt` on the camera. |
| Nothing uploads while the vehicle is armed | That is by design. Uploads wait until the vehicle has disarmed. **Upload now** works even while armed. |
| The recording in progress is not in the cloud | The file being recorded is sent when the recording ends. |
| The status says *N file(s) could not be uploaded* | A file that cannot be read, or whose name or path the service cannot take, is skipped, and the others are still sent. The camera's log says which file. |
| The status says *N unfinished file(s) (\*.part, \*.tmp) left in the folders* | Files being written are not sent. Ones that have not changed for ten minutes were left behind by a crash or a power cut. They are not sent and not deleted; delete them yourself (the camera's log says where they are). |

## Removing access

- On the camera: Cloud Upload tab, **Sign out** (Google Drive) or **Remove
  credentials** (Dropbox). This deletes the saved key from the camera.
- Google: <https://myaccount.google.com/permissions>, choose **AP_CameraGimbal**,
  **Remove access**. Do this too if the camera is lost.
- Dropbox: <https://www.dropbox.com/account/connected_apps>, choose your app,
  **Disconnect**.

## How safe is this?

- The camera can reach only what you allowed. With Dropbox that is one app
  folder. With Google Drive it is the files and folders the camera made itself.
- The key is stored on the camera in a file only the camera software can read. The web page never shows them again. On the ZR10 that file
  is on the SD card with the other settings, and a card has no file permissions,
  so anyone who holds the card can read it: keep the card safe, and if it is
  lost, revoke the app's access in your Google or Dropbox account.
- With **After uploading** set to *delete*, a photo or recording is deleted from
  the camera only after the service reports the same size and checksum as the
  local file.
- A file with the same name as one already in the cloud folder, but different
  contents, replaces it. File names come from the camera's date and time, so two
  cameras sharing one folder, or a camera whose clock was not set when it took a
  picture, can produce the same name. Give each camera its own **Folder**, and
  use *keep* rather than *delete* if that worries you.

## For developers

The camera signs in to Google with Google's sign-in for devices without a keyboard
(the OAuth 2.0 device flow). It uses one OAuth client, owned by ArduPilot, for every
camera: a **TVs and Limited Input devices** client in a Google Cloud project with the
Google Drive API enabled, a published consent screen named AP_CameraGimbal, and the
`https://www.googleapis.com/auth/drive.file` scope only. Its client ID and secret are in
[`include/apcam/cloud_clients.h`](../include/apcam/cloud_clients.h). An installed program
cannot keep a secret, so Google does not treat this one as a secret.

To build with another client (your own, for testing), make one as above and pass it to
the build: `make a8 GOOGLE_CLIENT_ID=... GOOGLE_CLIENT_SECRET=...`. A refresh token works
only with the client that issued it, so the camera saves the client ID and secret with
the token, and a camera keeps working with the client it signed in with.
