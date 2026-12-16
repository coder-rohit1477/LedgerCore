#pragma once

// The CLI's text-to-domain translations are the ones it shares with the
// server (ledgercore/textinput/TextInput.h); this header makes them
// available under their CLI names.

#include "ledgercore/textinput/TextInput.h"

namespace ledgercore::cli {

using textinput::parseAccountCode;
using textinput::parseAccountType;
using textinput::parseAmount;
using textinput::parseCurrency;
using textinput::parseDate;

} // namespace ledgercore::cli
