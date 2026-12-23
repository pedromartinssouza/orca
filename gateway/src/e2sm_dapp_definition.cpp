#include "e2sm_dapp_definition.h"
#include "E2SM-DAPP-RANFunctionDefinition.h"
#include "DAppE3Subscription-Item.h"
#include "DAppE3Subscription-List.h"
#include "RANFunctionDefinition-Report-Item.h"
#include "RANFunctionDefinition-Report.h"
#include "SubscribedE3RANFunction-ID.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>

// Returns a view of a constant, which the encoder only reads.
static PrintableString_t printable(const char* text)
{
  PrintableString_t s = {};
  s.buf               = reinterpret_cast<uint8_t*>(const_cast<char*>(text));
  s.size              = std::strlen(text);
  return s;
}

std::vector<uint8_t> encode_e2sm_dapp_ran_function_definition(const std::vector<dapp_subscription>& dapps)
{
  E2SM_DAPP_RANFunctionDefinition_t msg        = {};
  msg.ranFunction_Name.ranFunction_ShortName   = printable(e2sm_dapp_short_name);
  msg.ranFunction_Name.ranFunction_E2SM_OID    = printable(e2sm_dapp_oid);
  msg.ranFunction_Name.ranFunction_Description = printable(e2sm_dapp_description);

  // The ASN.1 lists only point at these, which outlive the encoder call. Deques keep the addresses stable.
  std::vector<const dapp_subscription*> sorted;
  for (const dapp_subscription& d : dapps) {
    sorted.push_back(&d);
  }
  std::sort(sorted.begin(), sorted.end(), [](auto* a, auto* b) { return a->dapp_id < b->dapp_id; });
  std::deque<DAppE3Subscription_Item_t>    items;
  std::deque<SubscribedE3RANFunction_ID_t> functions;

  DAppE3Subscription_List_t           list        = {};
  RANFunctionDefinition_Report_Item_t report_item = {};
  RANFunctionDefinition_Report_t      report      = {};
  if (!sorted.empty()) {
    for (const dapp_subscription* d : sorted) {
      DAppE3Subscription_Item_t& item = items.emplace_back();
      item.dapp_id                    = d->dapp_id;
      for (uint32_t f : d->e3_ran_functions) {
        ASN_SEQUENCE_ADD(&item.subscribed_e3_ran_functions.list, &functions.emplace_back(f));
      }
      ASN_SEQUENCE_ADD(&list.list, &item);
    }
    report_item.ric_ReportStyle_Type             = 1;
    report_item.ric_ReportStyle_Name             = printable("dApp E3 subscriptions");
    report_item.ric_IndicationHeaderFormat_Type  = 1;
    report_item.ric_IndicationMessageFormat_Type = 1;
    report_item.dappE3Subscriptions              = &list;
    ASN_SEQUENCE_ADD(&report.ric_ReportStyle_List.list, &report_item);
    msg.ranFunctionDefinition_Report = &report;
  }

  std::vector<uint8_t> out(64 * 1024);
  asn_enc_rval_t       res =
      aper_encode_to_buffer(&asn_DEF_E2SM_DAPP_RANFunctionDefinition, nullptr, &msg, out.data(), out.size());
  // The encoder counts bits.
  out.resize(res.encoded < 0 ? 0 : (res.encoded + 7) / 8);

  // Only the arrays of the lists are allocated here, not their elements.
  for (auto& item : items) {
    free(item.subscribed_e3_ran_functions.list.array);
  }
  free(list.list.array);
  free(report.ric_ReportStyle_List.list.array);
  return out;
}
