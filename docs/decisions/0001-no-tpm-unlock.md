# 0001: No TPM unlock

Date: 2026-12-18. Status: accepted.

## Context

The UEFI station already has the TPM release a TOTP seed sealed to a known
boot (DESIGN 12.15). The same mechanism could release a key that opens the
shelf and the OS root, with a short PIN or with nothing typed at all.

## Decision

The passphrase stays the only way to unlock the personal OS. The TPM is used
to show that the boot is the enrolled one, never to hold a key to the disk.

## Alternatives rejected

**No PIN.** A stolen machine decrypts itself.

- The login screen becomes the lock, and the disk key is in RAM after every
  power-on.
- A discrete TPM can be reset and fed the known-good measurements. AMD
  firmware TPMs on Zen 2 and Zen 3 have had their state extracted (faulTPM).
- A thief can replace the root partition with a LUKS volume of their own. The
  station still releases the key, the initramfs asks for a passphrase when
  the key does not open their volume, and their system then finds the real
  key under `/run/credentials`. Closing this takes changes in the OS's
  initramfs that mkstick cannot check.
- Every UKI on the shelf would be handed the key, a rescue image included.

**A PIN.** The TPM's lockout is what makes a short PIN safe, so a TPM that is
broken leaves only the PIN's length. That trades a passphrase whose strength
is argon2id and the user's secret for one that depends on the chip.

**One unattended boot, armed before a planned reboot.** Smaller exposure, but
the same initramfs changes, and a machine that does not come back up stays
armed.

## Consequences

- A remote reboot needs someone at the machine to type the passphrase.
- Sealing and unsealing were built and tested against swtpm, then dropped
  rather than kept unused.
