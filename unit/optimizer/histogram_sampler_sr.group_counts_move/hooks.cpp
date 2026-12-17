/* appended to src/optimizer/histogram/histogram_sampler_sr.cpp (SERVER_MODE): group_counts () is a template in an
 * anonymous namespace; this calls it for a string sample. */
std::vector<std::pair<std::string, std::int64_t>>
unitseam_group_counts_str (std::vector<std::string> &samples)
{
  return group_counts<std::string> (samples);
}
