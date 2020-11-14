# switchd

Runs commands when system button/switch states trigger.

## Events

- power_button
- restart_button
- sleep_button
- suspend_button
- lid_closed
- lid_opened
- dock_attached
- dock_detached

## How to run

```
switchd \
	power_button poweroff \
	lid_closed pm-suspend \
	dock_attached "echo 'wait where did that come from'"
```

## Contact

Go to #kennylevinsen @ chat.freenode.net to discuss.
