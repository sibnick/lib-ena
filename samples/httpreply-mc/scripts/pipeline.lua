-- Pipelined wrk client for the TFB plaintext method. [Ticket
-- c5408a53e8]
--
-- Content copied verbatim from the official TechEmpower verifier
-- toolset:
--   github.com/TechEmpower/FrameworkBenchmarks
--   commit 57d92fbec6f8fd7431bc77326dd0484e60c96e20
--   toolset/wrk/pipeline.lua
-- The TFB plaintext test type (toolset/test_types/plaintext/
-- plaintext.py) names this script and passes pipeline depth 16 as
-- its single argument.
--
-- How it works with wrk 4.x: wrk calls init once per thread. The
-- script builds one buffer that holds depth formatted requests. The
-- request function returns that whole buffer, so each connection
-- write puts depth requests on the wire at once. wrk then reads the
-- responses back in order and counts each one.
--
-- Usage, the official form from toolset/wrk/pipeline.sh:
--   wrk -H 'Accept: <plaintext accept>' -H 'Connection: keep-alive' \
--       --latency -d <secs> -c <conns> --timeout 8 -t <threads> \
--       <url> -s pipeline.lua -- 16

init = function(args)
  local r = {}
  local depth = tonumber(args[1]) or 1
  for i=1,depth do
    r[i] = wrk.format()
  end
  req = table.concat(r)
end

request = function()
  return req
end