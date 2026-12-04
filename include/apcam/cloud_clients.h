#ifndef APCAM_CLOUD_CLIENTS_H
#define APCAM_CLOUD_CLIENTS_H
/* The OAuth client the camera signs in to Google Drive with, so that users need no Google Cloud project of their own.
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

#endif
