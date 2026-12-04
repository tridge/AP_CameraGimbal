#ifndef APCAM_CLOUD_CLIENTS_H
#define APCAM_CLOUD_CLIENTS_H
/* The OAuth clients the camera signs in to the cloud services with (see web/APC_CloudSignIn.h), so that users need no
 * Google Cloud project or Dropbox app of their own.
 *
 * Google Drive's is a "TVs and Limited Input devices" client with only the drive.file scope (the camera sees only the
 * files it created). Its secret is committed on purpose: Google does not treat the secret of an installed app as
 * confidential, as every copy of the program contains it, and it gives no access without a user signing in. A build can
 * use another client: make GOOGLE_CLIENT_ID=... GOOGLE_CLIENT_SECRET=... With no client ID, the web page says this
 * firmware cannot sign in to Google Drive. */
#ifndef APCAM_GOOGLE_CLIENT_ID
#define APCAM_GOOGLE_CLIENT_ID "705351966933-ph27b97sps6g8ohep7l7pd68360gkrvl.apps.googleusercontent.com"
#endif
#ifndef APCAM_GOOGLE_CLIENT_SECRET
#define APCAM_GOOGLE_CLIENT_SECRET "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"
#endif

/* Google's sign-in for devices without a keyboard: the camera gets a short code, and the user enters it at Google's
 * page on any phone or computer. */
#define APCAM_GOOGLE_AUTH_HOST "oauth2.googleapis.com"
#define APCAM_GOOGLE_DRIVE_SCOPE "https://www.googleapis.com/auth/drive.file"

/* The Dropbox app the camera signs in to, so that users need no Dropbox app of their own. It is an "App folder" app
 * (the camera sees only Apps/<app name>) with the files.metadata.read and files.content.write permissions. The camera
 * signs in with PKCE, so only the app key is needed: it is public, and the app secret is never used. A build can use
 * another app: make DROPBOX_APP_KEY=... With no app key, the web page says this firmware cannot sign in to Dropbox.
 *
 * ArduPilot's app key below is committed on purpose: an app key only identifies the app, and it is sent in the clear
 * in the sign-in link the user opens. It is not a secret and gives no access to any account. */
#ifndef APCAM_DROPBOX_APP_KEY
#define APCAM_DROPBOX_APP_KEY "swcr2q9e7uj4sak"
#endif

/* The user opens the authorize page in their browser; with no redirect address, Dropbox shows them a code to copy
 * back to the camera, which exchanges it at the API host. */
#define APCAM_DROPBOX_AUTHORIZE_URL "https://www.dropbox.com/oauth2/authorize"
#define APCAM_DROPBOX_API_HOST "api.dropboxapi.com"
#define APCAM_DROPBOX_SCOPES "files.metadata.read files.content.write"

#endif
