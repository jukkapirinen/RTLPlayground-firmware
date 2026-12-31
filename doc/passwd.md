# Password

## Plaintext passwords

Legacy `passwd <password>` lines in the startup configuration (or entered via the serial console / raw startup config editor) remain supported for backward compatibility. Choosing **Save to flash** in the web UI automatically upgrades any eligible plaintext `passwd <password>` line (1–20 bytes, no whitespace) to a salted BLAKE3 hash.

## Hashed passwords

Setting a password in **System → Admin password** hashes it in the browser with BLAKE3 (42 iterations and a fresh random 4-byte salt) and sends a `passwd blake3` record to the switch — the plaintext password is not stored in the startup configuration.

To supply a pre-generated record manually, use this format (decimal count from 1 to 64 without leading zeros, an eight-digit hexadecimal salt, and a 32-digit hexadecimal digest; malformed records are treated as plaintext):

```text
passwd blake3 <iterations> <salt> <digest>
```

Run `tools/passwd [blake3] [iterations [salt]]` with `b3sum` installed. It prompts without echo or reads a password from stdin. Use 1–20 password bytes without NUL or ASCII whitespace. The defaults are BLAKE3, 42 iterations and a random salt. A fixed per-device salt makes repeated builds reproducible.

- **Change the running switch.** Paste the record into **System → Console**, enter it at the serial console, or send it as the body of an authenticated `POST /cmd`. Sign in with the new password and choose **Save to flash** while the command is still in history.
- **Provision a startup configuration.** Put the record on its own line and remove any other `passwd` lines. Write the full configuration in the web config editor or upload it using authenticated multipart `POST /config`, then reboot. The last successful `passwd` command wins.
- **Build a firmware image.** Put the record in `config.txt` or the file passed to `make CONFIG=...`. Firmware upgrades preserve the switch's saved startup configuration.

Anyone with the hash can test password guesses offline. HTTP sends the login password in cleartext, and debug builds log raw HTTP input.

Before downgrading to firmware without hash support, replace the `passwd blake3 ...` line with a plaintext `passwd <password>` line in the raw startup config editor (**System → Startup configuration → Write**) or via the serial console, and confirm the saved configuration contains the plaintext password before flashing.
