#pragma once

#include "globals.h"

// RAII guard for per-thread TLS::hooking_quirk_protection.
// Saves and restores the previous value so nested guards remain composable and
// early returns cannot leave quirk protection enabled.
class ScopedHookingQuirkProtection
{
	TLS *tls;
	bool previous;

  public:
	explicit ScopedHookingQuirkProtection(bool value = true) : tls(get_tls()), previous(tls->hooking_quirk_protection)
	{
		tls->hooking_quirk_protection = value;
	}
	~ScopedHookingQuirkProtection()
	{
		tls->hooking_quirk_protection = previous;
	}
	ScopedHookingQuirkProtection(const ScopedHookingQuirkProtection &) = delete;
	ScopedHookingQuirkProtection &operator=(const ScopedHookingQuirkProtection &) = delete;
	ScopedHookingQuirkProtection(ScopedHookingQuirkProtection &&) = delete;
	ScopedHookingQuirkProtection &operator=(ScopedHookingQuirkProtection &&) = delete;
};
