#!/usr/bin/env ruby
# Run the required check's real shell against GitHub needs payloads.
require "json"
require "open3"
require "yaml"

jobs = YAML.safe_load_file(".github/workflows/build-check.yml", aliases: true).fetch("jobs")
summary = jobs.fetch("build-check-summary")
gates = %w[resolve-suite build asan tsan]
missing = ["changes", *gates] - summary.fetch("needs")
abort "Missing required gates: #{missing.join(', ')}" unless missing.empty?
abort "Summary must always run" unless summary["if"] == "always()"

%w[asan tsan].each do |id|
  job = jobs.fetch(id)
  abort "Wrong platform for #{id}" unless job["runs-on"] == "ubuntu-24.04-arm" &&
    job.dig("container", "image") == "debian:trixie-slim"
  abort "Not an independent code gate: #{id}" unless job["needs"] == "changes" &&
    job["if"] == "needs.changes.outputs.code == 'true'" && !job["continue-on-error"]
end

step = summary.fetch("steps").last
abort "Missing needs input" unless step.dig("env", "NEEDS") == "${{ toJSON(needs) }}"
def check(script, expected, code, results = {})
  needs = %w[changes resolve-suite build asan tsan].to_h do |job|
    [job, {result: results.fetch(job, "success")}]
  end
  needs["changes"][:outputs] = {code: code}
  needs.delete_if { |_, data| data[:result].nil? }
  output, status = Open3.capture2e({"NEEDS" => JSON.generate(needs)}, "bash", "-eo", "pipefail", "-c", script)
  abort "code=#{code} #{results}: expected #{expected}, got #{status}: #{output}" unless status.exitstatus == expected
end

script = step.fetch("run")
check(script, 0, "true")
check(script, 0, "false", gates.to_h { |job| [job, "skipped"] })
check(script, 1, nil)
check(script, 1, "false", "changes" => "skipped")
summary.fetch("needs").each do |job|
  check(script, 1, "true", job => nil)
  check(script, 1, "true", job => "skipped")
  %w[true false].product(%w[failure cancelled]).each do |code, result|
    check(script, 1, code, job => result)
  end
end
puts "Build Check summary: all cases passed"
