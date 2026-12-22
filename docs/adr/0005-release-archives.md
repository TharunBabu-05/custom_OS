# 0005 Publish binary archives through releases

Store source, sidecars, checksums and evidence in Git. Stage release images and SDK ZIPs outside the tracked tree. The release verifier binds the artifact set to its source revision and SDK projection. The staged BOM and checksum list bind the files delivered to users.

Retire legacy ZIPs only after uploading and independently verifying the bytes at their tagged release URLs. Remove a verified ZIP from the active tree and the allowlist together. Keep historical commits and the retirement record. This avoids a repository-wide history rewrite.
