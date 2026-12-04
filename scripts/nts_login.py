#!/usr/bin/env python3
"""
One-time NTS sign-in for the live tracklist ("what track is playing").

    uv run scripts/nts_login.py
    <password-manager-cli> | uv run scripts/nts_login.py you@example.com

NTS's live tracklist (live_tracks in their Firestore, project nts-ios-app) is
a Supporters feature, so reading it needs a signed-in NTS account. This asks
for your NTS email and password, signs in with Firebase once, and saves only
the long-lived Firebase *refresh token* to .nts_auth.json (gitignored).

The password is never written anywhere. The firmware build embeds the refresh
token (see scripts/fav_bundle_prebuild.py) and the panel trades it for an
hour-long ID token whenever it needs one. Revoke it any time by changing your
NTS password; then run this again.

Accounts that sign in to NTS with Google or Apple have no password here; use
"forgot password" on nts.live to give the account one first.
"""
import getpass
import json
import os
import sys
import urllib.error
import urllib.request

# NTS's public web config (www.nts.live app bundle, firebase apiKey for nts-ios-app).
API_KEY = "AIzaSyA4Qp5AvHC8Rev72-10-_DY614w_bxUCJU"
PROJECT = "nts-ios-app"
OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".nts_auth.json")


def post(url, body, headers=None):
    req = urllib.request.Request(url, json.dumps(body).encode(),
                                 {"Content-Type": "application/json", **(headers or {})})
    try:
        return json.load(urllib.request.urlopen(req, timeout=15))
    except urllib.error.HTTPError as e:
        try:
            msg = json.load(e)["error"]["message"]
        except Exception:  # noqa: BLE001
            msg = str(e)
        raise SystemExit(f"NTS sign-in failed: {msg}")


def latest_track(id_token, stream_id):
    body = {"structuredQuery": {
        "from": [{"collectionId": "live_tracks"}],
        "where": {"fieldFilter": {"field": {"fieldPath": "stream_id"}, "op": "EQUAL",
                                  "value": {"stringValue": stream_id}}},
        "orderBy": [{"field": {"fieldPath": "start_time"}, "direction": "DESCENDING"}],
        "limit": 1}}
    rows = post(f"https://firestore.googleapis.com/v1/projects/{PROJECT}/databases/(default)"
                f"/documents:runQuery", body, {"Authorization": "Bearer " + id_token})
    for row in rows:
        f = row.get("document", {}).get("fields")
        if not f:
            continue
        artists = [v.get("stringValue", "") for v in
                   f.get("artist_names", {}).get("arrayValue", {}).get("values", [])]
        return f"{', '.join(artists)} - {f.get('song_title', {}).get('stringValue', '')}" \
               f"  (since {f.get('start_time', {}).get('timestampValue', '?')})"
    return "(nothing yet)"


def main():
    email = input("NTS email: ").strip() if len(sys.argv) < 2 else sys.argv[1]
    if sys.stdin.isatty():
        password = getpass.getpass("NTS password (not shown, not saved): ")
    else:
        # Piped in, e.g. from a password manager's CLI:
        #   <password-cli> | uv run scripts/nts_login.py you@example.com
        password = sys.stdin.readline().rstrip("\r\n")
    r = post("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=" + API_KEY,
             {"email": email, "password": password, "returnSecureToken": True})
    del password
    with open(OUT, "w") as f:
        json.dump({"refresh_token": r["refreshToken"]}, f)
    os.chmod(OUT, 0o600)
    print(f"Signed in. Refresh token saved to {os.path.normpath(OUT)} (gitignored).")

    print("Checking the live tracklist with it:")
    for sid in ("nts1", "nts2", "poolside"):   # channels are "nts1"/"nts2"; mixtapes by alias
        print(f"  {sid:>9}: {latest_track(r['idToken'], sid)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
