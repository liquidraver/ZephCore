/*
 * SPDX-License-Identifier: MIT
 * The companion's _serial: upstream's MultiSerialInterface, plus the one rule
 * ZephCore adds on top of it — a reply belongs to the client whose command it
 * answers, and is never lost to that client's full transport.
 *
 * A reply (code < 0x80) goes to the client the last command came from; every
 * other connected client gets a copy if it has room, and nothing more. If the
 * asking client cannot take it, it is held for that client alone and reported
 * as sent, so callers that retry (contact and message sync) do not send it
 * twice. While it is held, nothing else is written and no command is read: the
 * asking client sees replies in order. retry() sends it to that client once it
 * has room, or drops it once that client is gone; drop() discards it when the
 * session ends. The contact dump is paced by the asking client. Pushes
 * (>= 0x80) stay lossy and go to every client. LLD 08. Main thread only.
 */

#pragma once

#include <string.h>
#include <helpers/MultiSerialInterface.h>

class CompanionSerial : public BaseSerialInterface {
	MultiSerialInterface &_inner;
	BaseSerialInterface *_held_for = nullptr;  /* the client a held reply belongs to */
	BaseSerialInterface *_answering = nullptr;  /* overrides the last command's client */
	uint16_t _held_len = 0;  /* 0 = nothing held */
	uint8_t _held[MAX_FRAME_SIZE];

	static bool listening(const BaseSerialInterface *t)
	{
		return t != nullptr && t->isEnabled() && t->isConnected();
	}

	/* The client replies belong to, while it is connected. */
	BaseSerialInterface *asker() const
	{
		BaseSerialInterface *t = _answering != nullptr ? _answering : _inner.lastSource();

		return listening(t) ? t : nullptr;
	}

public:
	explicit CompanionSerial(MultiSerialInterface &inner) : _inner(inner) {}

	/* The client the last command came from: the owner of a multi-frame reply. */
	BaseSerialInterface *source() const { return _inner.lastSource(); }
	/* Until answerSource(), write and pace for `client`, whoever asked last. */
	void answer(BaseSerialInterface *client) { _answering = client; }
	void answerSource() { _answering = nullptr; }

	void enable() override { _inner.enable(); }
	void disable() override { _inner.disable(); }
	bool isEnabled() const override { return _inner.isEnabled(); }
	bool isConnected() const override { return _inner.isConnected(); }
	void loop() override { _inner.loop(); }

	/* Busy while a reply is held, else as busy as the asking client (any
	 * client, once it is gone). */
	bool isWriteBusy() const override
	{
		const BaseSerialInterface *a = asker();

		if (_held_len != 0) {
			return true;
		}
		return a != nullptr ? a->isWriteBusy() : _inner.isWriteBusy();
	}

	size_t writeFrame(const uint8_t src[], size_t len) override
	{
		if (len == 0 || len > MAX_FRAME_SIZE || _held_len != 0) {
			return 0;
		}
		/* Nobody to hold it for; holding would stall the next session */
		if (!_inner.isConnected()) {
			return 0;
		}
		if (src[0] >= 0x80) {
			return _inner.writeFrame(src, len);
		}

		BaseSerialInterface *a = asker();

		for (int i = 0; i < MAX_INTERFACES; i++) {
			BaseSerialInterface *t = _inner.interfaceAt(i);

			if (t != a && listening(t)) {
				(void)t->writeFrame(src, len);  /* a copy, only where it fits */
			}
		}
		if (a != nullptr && a->writeFrame(src, len) != len) {
			memcpy(_held, src, len);
			_held_len = (uint16_t)len;
			_held_for = a;
		}
		return len;
	}

	size_t checkRecvFrame(uint8_t dest[]) override
	{
		return _held_len != 0 ? 0 : _inner.checkRecvFrame(dest);
	}

	/* Send the held reply to its client if it has room now; drop it if that
	 * client is gone. */
	void retry()
	{
		if (_held_len == 0) {
			return;
		}
		if (!listening(_held_for) || _held_for->writeFrame(_held, _held_len) == _held_len) {
			drop();
		}
	}

	void drop()
	{
		_held_len = 0;
		_held_for = nullptr;
	}

	bool holding() const { return _held_len != 0; }
};
