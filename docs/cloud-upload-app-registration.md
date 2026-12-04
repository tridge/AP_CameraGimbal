# Registering the cloud upload apps (for developers)

Users do not need this page. Cameras sign in to Google Drive and Dropbox as ArduPilot's
apps, whose keys are in [`include/apcam/cloud_clients.h`](../include/apcam/cloud_clients.h).
You need this page to make a test app of your own, or to replace ArduPilot's app (a lost
key, a new owner). The user guide is [cloud-upload-setup.md](cloud-upload-setup.md).

A build uses your apps when you pass their keys to make:

```
make a8 GOOGLE_CLIENT_ID=... GOOGLE_CLIENT_SECRET=... DROPBOX_APP_KEY=...
```

**Do not use the official name for a test app.** Dropbox app names are unique across all of
Dropbox, so a test app called `AP_CameraGimbal` would stop ArduPilot's account registering
the real one. Name test apps with a suffix, such as `AP_CameraGimbal-test-<yourname>`
(Dropbox apps cannot be renamed later, so choose carefully). Google's consent screen name
is not unique, but the project ID is, so let Google generate it or add a suffix. The folder in the user's
Dropbox is the app's name with the underscore removed, so the official app's folder is
`Apps/APCameraGimbal`, and a test app's is `Apps/<your app name>` (with underscores removed).

A refresh token works only with the app that issued it, so a camera that signed in with one
app must sign in again after a build with another.

## Google Drive

The camera uses Google's sign-in for devices without a keyboard (OAuth 2.0 device flow).
It needs a Google Cloud project with the Drive API, a consent screen, and a
**TVs and Limited Input devices** OAuth client. The only scope is `drive.file`, which lets
the camera see just the files and folders it created.

1. **Create a project.** Open <https://console.cloud.google.com/projectcreate>, name it
   and create it. Google does not allow underscores in a project name, so use
   `APCameraGimbal` (for a test, `APCameraGimbal-test`). Google generates a lower-case
   project ID from it. Check that the project is selected in the top bar.
2. **Enable the Drive API.** Open
   <https://console.cloud.google.com/apis/library/drive.googleapis.com> and click **Enable**.
   If the page shows a green **API Enabled** beside the title (and a **Manage** button), it
   is already on.
3. **Set up the consent screen** in the **Google Auth Platform**
   (<https://console.cloud.google.com/auth/overview>, or search for it). A new project's
   Overview page shows **Get started**; click it and fill in the four steps:
   - **App Information:** app name `AP_CameraGimbal` for the official app (a test app:
     `AP_CameraGimbal-test`), and a user support email.
   - **Audience:** **External**.
   - **Contact Information:** the developer's email.
   - **Finish:** agree to the Google API Services User Data Policy, then **Continue** and
     **Create**. "OAuth configuration created!" appears.

   Then use the left menu:
   - **Data Access → Add or remove scopes:** add only
     `https://www.googleapis.com/auth/drive.file` (paste it into the manual box at the
     bottom if it is not listed), **Update**, **Save**.
   - **Audience → Test users → Add users:** add the Google accounts that will sign in. Leave
     the status as **Testing**. In this status only test users can sign in, and their
     refresh tokens expire after 7 days. That is enough for a test app.
4. **Create the client** (**Clients → Create client**; older consoles: **Credentials →
   Create credentials → OAuth client ID**). Choose the application type
   **TVs and Limited Input devices**, and name it `ap-cameragimbal-upload`. Copy the **Client ID** and
   **Client secret**.
5. **For a release app, publish it.** First fill in the **Branding** page: Google will not
   publish the app without an **Application home page**, an **Application privacy policy
   link** and an **Application terms of service link**, and each must be on a domain listed
   under **Authorized domains** (add the domains, for example `ardupilot.org` and
   `github.com`, there). Then **Audience → Publish app** (status **In production**).
   Without publishing, tokens expire after 7 days and only test users can sign in.
   `drive.file` is not a sensitive scope, so Google should not require a verification review.
   If it ever does, it needs proof of owning the domains (Google Search Console), which
   `github.com` cannot give: use pages on `ardupilot.org`.
6. **Put the keys in the build**: either on the make command line as above, or, for the
   official app, in `include/apcam/cloud_clients.h`. Google does not treat an installed
   app's client secret as secret, so it may be committed.

Test it: sign in from the web page's Parameters → Cloud Upload tab, go to
<https://www.google.com/device>, enter the code shown, and click **Allow**.

## Dropbox

The camera signs in with PKCE and no redirect address: the web page links to Dropbox's
sign-in page, the user clicks **Allow** and pastes back the code Dropbox shows, and the camera
exchanges it for tokens. Only the app key is needed. The app secret is never used.

1. Open <https://www.dropbox.com/developers/apps/create>.
2. Choose **Scoped access**, then **App folder**.
3. Name the app. Names are unique across all of Dropbox and cannot be changed later. The
   official app is `AP_CameraGimbal`; a test app needs a suffix (see above).
4. On the **Permissions** tab, tick `files.metadata.read` and `files.content.write`, then
   click **Save changes**.
5. On the **Settings** tab, copy the **App key** (it is public). Ignore the app secret.
6. **For a release app,** apply for **production** status on the **Settings** tab. An app in
   development status is limited to 500 users, which are the accounts that have signed in.
7. **Put the key in the build:** `DROPBOX_APP_KEY=...` on the make command line, or, for the
   official app, in `include/apcam/cloud_clients.h`.

The camera's files are in `Apps/<app name>/<Folder>/` in the user's Dropbox, where
**Folder** is the setting on the Cloud Upload tab.

Test it: sign in from the Cloud Upload tab with **Cloud service** set to Dropbox, open the
link, click **Allow** and paste the code back.

## Building with a changed key

`make` does not notice that a key variable has changed, so a rebuild can silently keep the
old key. After changing `GOOGLE_CLIENT_ID`, `GOOGLE_CLIENT_SECRET` or `DROPBOX_APP_KEY`, run
`touch web/APC_CloudSignIn.h` before `make`. Check that the camera can sign in with the
key you meant.
