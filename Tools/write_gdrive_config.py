# Writes Core/Net/GoogleDriveConfig.local.h (ignored by git) from the GDRIVE_CLIENT_ID and
# GDRIVE_CLIENT_SECRET environment variables, so a CI build can sign in to Google Drive without the
# client being in the repository. Does nothing if they aren't set.

import os
import sys

# Quotes around a value are easy to paste in along with it (it's copied from a #define).
client_id = os.environ.get("GDRIVE_CLIENT_ID", "").strip().strip('"').strip()
client_secret = os.environ.get("GDRIVE_CLIENT_SECRET", "").strip().strip('"').strip()
if not client_id or not client_secret:
	print("GDRIVE_CLIENT_ID / GDRIVE_CLIENT_SECRET not set, building without Google Drive sync")
	sys.exit(0)

for value in (client_id, client_secret):
	if any(c in value for c in '"\\\n'):
		sys.exit("Unexpected character in the Google Drive client")

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
path = os.path.join(root, "Core", "Net", "GoogleDriveConfig.local.h")
with open(path, "w", newline="\n") as f:
	f.write("// Written by Tools/write_gdrive_config.py. Ignored by git.\n")
	f.write("#pragma once\n\n")
	f.write('#define GOOGLE_CLIENT_ID_DESKTOP "%s"\n' % client_id)
	f.write('#define GOOGLE_CLIENT_SECRET_DESKTOP "%s"\n' % client_secret)
print("Wrote " + path)
