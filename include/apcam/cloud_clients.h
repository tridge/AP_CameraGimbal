#ifndef APCAM_CLOUD_CLIENTS_H
#define APCAM_CLOUD_CLIENTS_H
/* The OAuth clients the camera signs in to the cloud services with (see web/APC_CloudSignIn.h).
 *
 * Google Drive's, so that users need no Google Cloud project of their own.
 * It is a "TVs and Limited Input devices" client with only the drive.file scope (the camera sees only the files it
 * created). Its secret is not a secret in Google's sense: an installed app cannot keep one, and Google expects it to
 * ship in the program. A build can use another client: make GOOGLE_CLIENT_ID=... GOOGLE_CLIENT_SECRET=...
 * With no client ID, the web page says this firmware cannot sign in to Google Drive. */
#ifndef APCAM_GOOGLE_CLIENT_ID
#define APCAM_GOOGLE_CLIENT_ID ""
#endif
#ifndef APCAM_GOOGLE_CLIENT_SECRET
#define APCAM_GOOGLE_CLIENT_SECRET ""
#endif

/* Google's sign-in for devices without a keyboard: the camera gets a short code, and the user enters it at Google's
 * page on any phone or computer. */
#define APCAM_GOOGLE_AUTH_HOST "oauth2.googleapis.com"
#define APCAM_GOOGLE_DRIVE_SCOPE "https://www.googleapis.com/auth/drive.file"

/* The Dropbox app the camera signs in to, so that users need no Dropbox app of their own. It is an "App folder" app
 * (the camera sees only Apps/<app name>) with the files.metadata.read and files.content.write permissions. The camera
 * signs in with PKCE, so only the app key is needed: it is public, and the app secret is never used. A build can use
 * another app: make DROPBOX_APP_KEY=... With no app key, the web page says this firmware cannot sign in to Dropbox. */
#ifndef APCAM_DROPBOX_APP_KEY
#define APCAM_DROPBOX_APP_KEY ""
#endif

/* The user opens the authorize page in their browser; with no redirect address, Dropbox shows them a code to copy
 * back to the camera, which exchanges it at the API host. */
#define APCAM_DROPBOX_AUTHORIZE_URL "https://www.dropbox.com/oauth2/authorize"
#define APCAM_DROPBOX_API_HOST "api.dropboxapi.com"
#define APCAM_DROPBOX_SCOPES "files.metadata.read files.content.write"

#endif
