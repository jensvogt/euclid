# ENS email subscriptions

An ENS topic can deliver every message it receives as a plain-text email, besides (or instead of)
handing it to EQS queues. A subscription of type `EMAIL` names an address; each message published
to the topic is then sent to it through an SMTP server.

```bash
euclid-cli ens subscribe --source-ern alerts --type EMAIL --target-ern ops@example.com
euclid-cli ens publish-message --topic alerts --body "Disk /data is 95% full" \
    --attributes '{"subject": {"type": "string", "value": "Disk full on node-3"}}'
euclid-cli ens list-emails --topic alerts            # what has not gone out yet, or could not
```

The subject is the message's `subject` attribute (a string), or the topic's name, after the
configured prefix. The body is the message body, sent as UTF-8.

## Configuration

Off by default. Under `euclid.modules.ens.smtp`:

| key                  | default         | meaning                                                                                       |
|----------------------|-----------------|-----------------------------------------------------------------------------------------------|
| `enabled`            | `false`         | Nothing is subscribed or sent while this is false. Emails already queued wait.               |
| `host`, `port`       | `localhost`, 25 | The SMTP server.                                                                              |
| `security`           | `opportunistic` | `none`, `opportunistic` (STARTTLS when offered, unverified), `starttls` (required), `tls` (465) |
| `verify-certificate` | `true`          | Certificate and host name check for `starttls` and `tls`.                                     |
| `ca-file`            |                 | Extra CA bundle to trust.                                                                     |
| `username`, `password` |               | AUTH PLAIN/LOGIN. Never sent over an unencrypted connection.                                  |
| `from`               | `euclid@<host>` | Sender address.                                                                               |
| `allowed-domains`    | `[]`            | Recipient domains a subscription may name. Empty allows any.                                  |
| `subject-prefix`     | `[euclid]`      |                                                                                               |
| `timeout`            | 30              | Seconds per SMTP step (connect, handshake, each command).                                     |
| `max-attempts`       | 10              | Attempts before an email that keeps failing temporarily is given up.                          |
| `failed-retention`   | 1209600         | Seconds a failed email is kept for `list-emails`.                                             |
| `poll-interval`      | 5               | Seconds between looks at the outbox, per ENS instance.                                        |

ENS reads `euclid.json` when it starts, so restart the module after changing any of these settings:

```bash
euclid-cli emm restart-module --module ens
```

### Sending without an external relay

Run a mail server on the same machine and leave `host` at `localhost`:

```bash
sudo apt install postfix          # "Internet Site", system mail name = your domain
```

```json
"smtp": { "enabled": true, "from": "euclid@example.com", "allowed-domains": ["example.com"] }
```

Postfix then delivers straight to each recipient's MX. Whether the mail is accepted there depends
on outbound port 25 being open, on a static IP with reverse DNS, and on SPF/DKIM for the sender's
domain. Without those, use an authenticated relay instead (`port` 587, `security` `starttls`,
`username`/`password`).

## Delivery

A publish writes one row per EMAIL subscription into the `ens_email` collection: the outbox.
Every ENS instance works through it. An email is claimed before it is sent, so no two instances
send the same one. What happens next depends on the server's answer:

- **accepted**: the row is deleted.
- **refused for good** (a 5xx to the sender, the recipient or the message): `FAILED` at once.
- **anything else** (4xx, unreachable, timeout, TLS or AUTH trouble): tried again after 30 s,
  2 min, 8 min, 32 min, then hourly, until `max-attempts`, then `FAILED`.

An instance that dies while sending leaves its claim to run out (at least five minutes, and longer
with a longer `timeout`), and the email is then claimed again. A message can therefore be sent
twice, but it is not lost. Failed emails are removed after `failed-retention`.

`resend-messages` sends emails again too, like it delivers to queues again. Each address is
checked against `allowed-domains` when it is subscribed. Changing the list later does not affect
existing subscriptions.

Metrics: `ens-emails-sent` and `ens-emails-failed`, labelled by topic.
