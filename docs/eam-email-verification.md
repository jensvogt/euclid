# Verifying a new user's email address

EAM can make sure that a user can read the address they are registered with. Registering emails them
an 8-digit code, and their first login takes it. Until then their password alone lets them in
nowhere: they get no token and no access key, and HTTP Basic, FTP and SFTP refuse them as well.

```bash
euclid-cli eam register --user jane --email jane@example.com --password <secret> \
    --region eu-central-1 --account-id <account>

# jane, later:
euclid-cli eam login --user jane --password <secret>
# Your email address has to be verified: a code was sent to it
# Verification code:
```

Without a terminal, pass the code with `--code`. Logging in without a code sends a new one, which
replaces the last, unless that was sent within `resend-interval`: so it does not matter that the one
sent on registering has usually expired by then.

An administrator who mistyped the address corrects it with `change-email`, and the next login sends
a code to the new one.

## Verifying before registering

An administrator who can get at the code can have the address verified before there is a user:

```bash
euclid-cli eam send-registration-code --user jane --email jane@example.com
euclid-cli eam register ... --code 12345678
```

That user is not asked again.

## Configuration

Off by default. Under `euclid.modules.eam.email-verification`:

| key               | default | meaning                                                             |
|-------------------|---------|---------------------------------------------------------------------|
| `enabled`         | `false` | Whether a new user's first login takes a code.                      |
| `code-ttl`        | 600     | Seconds a code is accepted.                                         |
| `max-attempts`    | 5       | Codes that may be tried before a new one has to be sent.            |
| `resend-interval` | 60      | Seconds before another code is sent for the same user and address.  |

The mail server and the sender are the ones under `euclid.modules.ens.smtp` - see
[ENS email](ens-email.md). Its `enabled` and `allowed-domains` are about subscriptions and do not
matter here. Restart the module after a change: `euclid-cli emm restart-module --module eam`. The
gateway (`eag`) and running FTP and SFTP servers read `enabled` too, and need the same.

Switching it on asks nothing of users who are already there. Switching it off lets everybody in with
their password, those who never entered a code included; switched on again, it asks them for one.

## What takes no code

- **The first account** of an installation, which is registered before anybody can have set up a
  mail server.
- **Addresses under `.invalid`**, a domain reserved for addresses that do not exist. Worker nodes'
  principals are registered with one.
- **Users that are not registered**: those a federated login creates, whose address comes from the
  identity provider, and those made by `copy-user`. A verified user whose address is changed with
  `change-email` is not asked for a code either.

## For a client

`login` and `register` take the code as `verificationCode`. `send-registration-code`, which takes
`userId` and `email`, and `register` need an administrator. The status says what to do next:

| action                   | status | meaning                                                             |
|--------------------------|--------|---------------------------------------------------------------------|
| `login`                  | 428    | A code is needed and none was given; it has been emailed.           |
| `login`                  | 422    | Wrong code: ask for it again.                                       |
| `login`                  | 410    | Expired, used or tried too often: log in without one for a new one. |
| `login`                  | 502    | A code is needed, and the mail server did not take the email.       |
| `register`               | 422    | Wrong code: ask for it again.                                       |
| `register`               | 410    | Expired, used, tried too often or never sent: send a new one.       |
| `send-registration-code` | 429    | One was sent within `resend-interval`, and is still valid.          |
| `send-registration-code` | 502    | The mail server did not take the email.                             |

`login` answers with these only once the password is right; a wrong one is a 401, as for anybody.
`register` without a code succeeds even when the email could not be sent, since the first login sends
another.

A code belongs to one user ID and one address, exactly as written, is good for one use, and is stored
only as a hash.
