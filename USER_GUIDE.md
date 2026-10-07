# Door Lock System User Guide

This guide explains how to use the web dashboard for the door lock system, including logging in, checking the lock state, switching modes, managing access, reviewing events, and handling common administrator tasks.

## 1. Overview

The system is designed for a single door or gate with these main functions:

- Monitor current lock status and live device events
- Switch the door between manual operating modes
- Allow or deny access based on authorized employees and admins
- Open temporary guest access windows
- Review SMS command history and access logs
- Manage admin accounts and system credentials

The dashboard is the main control interface for operators. It can be opened in a browser after the system is running and the database is configured.

---

## 2. Logging In

1. Open the dashboard URL in your browser.
2. Enter your username or registered phone number.
3. Enter your password.
4. Click Login.

If an admin has MFA enabled, you will also be prompted for the authenticator code.

### Forgot credentials

On the login screen, click “Forgot credentials?”

- Use the phone number recovery option to recover the username.
- Password recovery requires the admin’s configured authenticator code.
- A phone number alone does not reveal or reset a password.

---

## 3. Dashboard Layout

After login, the dashboard shows a sidebar with several sections:

### Overview

This is the main control screen.

- Shows system status and live activity
- Displays quick mode buttons for the door
- Highlights current device connection state
- Displays recent events in the live audit log

### Allow List

This section lists people authorized to use the fingerprint scanner.

- Employee name
- Role
- Status
- Fingerprint backup information
- Quick actions for management

### Mode & Guest

Use this page to control the door’s operating mode and schedule temporary guest access.

Available modes:

- LOCK
- UNLOCK
- ADMIN
- AUTHORIZED
- GUEST

### SMS Log

Shows the history of SMS commands received through the GSM gateway.

Use this list to confirm:

- Incoming commands from phone numbers
- Command results
- Device target information
- Date and time of each action

### Access Log

Shows audit events and access decisions.

This log can help you review:

- Fingerprint access attempts
- SMS commands
- Key overrides
- Guest access activity
- Dashboard commands

### Admins

Use this screen to manage dashboard operators.

- Add an admin account
- Set admin username and password
- Link the admin to a phone number
- Track fingerprint enrollment status

---

## 4. Basic Operations

### 4.1 Switching the Door Mode

From the Overview page or the Mode & Guest page:

1. Choose the desired mode:
   - LOCK: block normal access
   - UNLOCK: allow access temporarily
   - ADMIN: admin-only access
   - AUTHORIZED: allow only authorized users
   - GUEST: permit temporary guest access
2. Click the mode button.
3. Wait for the confirmation message.

> If the device is offline, the command may remain pending until the lock reconnects.

### 4.2 Starting Guest Access

On the Mode & Guest page:

1. Select the guest window type:
   - Timed window
   - Scheduled window
2. Enter the required duration or date/time range.
3. Click “Start guest window”.

Guest mode keeps the door unlocked for the selected window and then returns to the normal policy.

### 4.3 Managing the Allow List

In the Allow List section:

- Review authorized users and their status
- Confirm which people are approved for fingerprint access
- Check whether fingerprint backups are available
- Remove or update authorized records as needed

This is the main list of people allowed to use the lock through the fingerprint system.

---

## 5. Reviewing Activity and Events

### Access Log

Use the Access Log to answer questions like:

- Who accessed the premises and when?
- Was a guest entry granted?
- Did a dashboard command or SMS message trigger an action?
- Was a lock event denied, overridden, or failed?

Use the event-type filter to narrow results such as:

- Fingerprint
- SMS command
- Key override
- Guest access
- Dashboard command

### SMS Log

Use the SMS Log to track commands sent by phone to the GSM gateway, such as:

- lock/unlock requests
- mode changes
- Wi-Fi provisioning commands
- other remote commands sent by administrators

This helps verify whether a command was received and processed.

---

## 6. Admin Management

The Admins page is used to control who can operate the dashboard.

### Add an admin

1. Open Admins.
2. Enter the admin phone number.
3. Enter the full name.
4. Enter a username and password if needed.
5. Click Add admin.

### Fingerprint enrollment for admins

To enroll an admin fingerprint:

1. Ensure the admin’s phone number and name match the dashboard record.
2. Send a message from that admin’s registered phone using the enrollment format.
3. Use a command like:
   `ENROLL Full Name ADMIN`

The system links the fingerprint to the admin record once it is properly matched.

---

## 7. SMS and Device Commands

The system uses the GSM channel and MQTT connection for remote communication with the lock device.

### Wi-Fi provisioning by SMS

An administrator can send a command such as:

```text
SETWIFI network-name|network-password
```

This stores the Wi-Fi configuration in the device and restarts the network connection.

### Device status

The dashboard monitors the device and shows whether it is online or offline. When the lock reconnects, pending actions or queued events may complete automatically.

---

## 8. Best Practices

- Keep admin credentials secure and change the default password immediately.
- Use the live logs regularly to confirm that events are being recorded correctly.
- Review the access log after any unusual event or failed attempt.
- Only grant guest access for the exact time required.
- Ensure the MQTT worker and database are running for live lock events and remote control.
- Keep admin fingerprint records updated and verify they match the correct phone number.

---

## 9. Troubleshooting

### The lock is not responding

- Check whether the device is offline in the Overview screen.
- Verify that the MQTT listener is running.
- Confirm the device is connected to Wi-Fi and that network settings are valid.
- Review the SMS and access logs to see whether commands were received.

### A command looks pending

Pending actions usually occur when the device is temporarily disconnected. Once the connection is restored, the action should be processed.

### Login fails

- Confirm the username or phone number is correct.
- Check the password.
- If MFA is enabled, provide the authenticator code.
- Use the username recovery option if needed.

### Guest access does not end as expected

- Check the selected window type and time range.
- Confirm the guest mode was started successfully.
- Review the access log for the mode transition.

---

## 10. Security Reminder

This system controls physical access to a facility. Treat dashboard access as a high-security function:

- Only authorized administrators should have login access
- Do not share passwords or MFA codes
- Keep audit logs available for review
- Investigate unusual or repeated access events promptly

---

## 11. Summary

The door lock dashboard is the main interface for managing access, monitoring events, and controlling lock modes. The most important tasks for daily operations are:

- log in securely
- monitor the Overview page
- switch modes when needed
- manage allowed users
- start guest windows only for approved periods
- review access and SMS logs regularly

This keeps the lock secure, auditable, and easy to manage.
