/* appended to src/query/parallel/px_scan/px_scan_checker.cpp (same TU): reach the namespace-local static judges
 * parallel_scan::is_ordered_list_source () and parallel_scan::is_input_order_free () from the test.
 *
 * Both are new in PR#9212 (CBRD-28181 follow-up); base 89c0e7a6e has neither. A fallback template in a namespace
 * nominated by a using-directive inside parallel_scan stands in for them: a qualified name parallel_scan::X finds the
 * TU's own X when the revision declares one and the fallback only when it does not ([namespace.qual]/2). The hooks
 * then return -1 ("absent at this revision") instead of failing to compile — the device of
 * storage/external_sort.run_shape and px_scan_checker.worker_sp.
 */
#include <type_traits>

namespace unitseam_absent
{
  struct absent_t
  {
  };
  template <typename... A> absent_t is_ordered_list_source (A &&...);
  template <typename... A> absent_t is_input_order_free (A &&...);
}

namespace parallel_scan
{
  using namespace unitseam_absent;
}

template <typename X>
static int
unitseam_px_ordered_t (X *x)
{
  using R = decltype (parallel_scan::is_ordered_list_source (x));
  if constexpr (std::is_same<R, unitseam_absent::absent_t>::value)
    {
      return -1;
    }
  else
    {
      return parallel_scan::is_ordered_list_source (x) ? 1 : 0;
    }
}

template <typename X>
static int
unitseam_px_order_free_t (X *x)
{
  using R = decltype (parallel_scan::is_input_order_free (x));
  if constexpr (std::is_same<R, unitseam_absent::absent_t>::value)
    {
      return -1;
    }
  else
    {
      return parallel_scan::is_input_order_free (x) ? 1 : 0;
    }
}

/* 1 true, 0 false, -1 the function is absent at this revision */
int
unitseam_px_ordered_list_source (XASL_NODE *xasl)
{
  return unitseam_px_ordered_t (xasl);
}

/* 1 true, 0 false, -1 the function is absent at this revision */
int
unitseam_px_input_order_free (XASL_NODE *xasl)
{
  return unitseam_px_order_free_t (xasl);
}
