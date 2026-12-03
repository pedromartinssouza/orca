#include "e2sm_dapp_definition.h"
#include "E2SM-DAPP-RANFunctionDefinition.h"

#include <cstring>

// Returns a view of a constant, which the encoder only reads.
static PrintableString_t printable(const char* text)
{
  PrintableString_t s = {};
  s.buf               = reinterpret_cast<uint8_t*>(const_cast<char*>(text));
  s.size              = std::strlen(text);
  return s;
}

std::vector<uint8_t> encode_e2sm_dapp_ran_function_definition()
{
  E2SM_DAPP_RANFunctionDefinition_t msg        = {};
  msg.ranFunction_Name.ranFunction_ShortName   = printable(e2sm_dapp_short_name);
  msg.ranFunction_Name.ranFunction_E2SM_OID    = printable(e2sm_dapp_oid);
  msg.ranFunction_Name.ranFunction_Description = printable(e2sm_dapp_description);

  std::vector<uint8_t> out(256);
  asn_enc_rval_t       res =
      aper_encode_to_buffer(&asn_DEF_E2SM_DAPP_RANFunctionDefinition, nullptr, &msg, out.data(), out.size());
  // The encoder counts bits.
  out.resize(res.encoded < 0 ? 0 : (res.encoded + 7) / 8);
  return out;
}
