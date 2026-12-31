-- RMF S3 跨平台配置同步 ReaScript（主要用于 macOS REAPER 内一键触发同步）
-- 依赖同仓库 tools/reaper_s3_sync.py（仅使用 Python 3 标准库）

local res_path = reaper.GetResourcePath()
local is_win = reaper.GetOS():match("Win") ~= nil
local sep = is_win and "\\" or "/"

local function find_sync_script()
  local info = debug.getinfo(1, "S")
  local script_path = info and info.source and info.source:sub(2) or ""
  local script_dir = script_path:match("^(.*)[/\\][^/\\]+$") or ""
  local candidates = {
    script_dir .. sep .. "reaper_s3_sync.py",
    script_dir .. sep .. ".." .. sep .. "tools" .. sep .. "reaper_s3_sync.py",
    res_path .. sep .. "Scripts" .. sep .. "RMF" .. sep .. "reaper_s3_sync.py",
  }
  for _, p in ipairs(candidates) do
    local f = io.open(p, "r")
    if f then
      f:close()
      return p
    end
  end
  return nil
end

local py_script = find_sync_script()
if not py_script then
  reaper.ShowMessageBox("未找到 reaper_s3_sync.py", "RMF S3 同步", 0)
  return
end

local ok, choice = reaper.GetUserInputs("RMF S3 跨平台同步", 1, "操作:", "sync")
if not ok or not choice or choice == "" then
  return
end

choice = choice:lower():gsub("%s+", "")
local allowed = { sync = true, push = true, pull = true, status = true, slots = true, rollback = true, test = true }
if not allowed[choice] then
  reaper.ShowMessageBox("无效操作: " .. choice, "RMF S3 同步", 0)
  return
end

local py_bin = is_win and "python" or "python3"
local cmd = string.format('"%s" "%s" %s --reaper-dir "%s"', py_bin, py_script, choice, res_path)
local out = reaper.ExecProcess(cmd, 180000) or ""
local exit_code, body = out:match("^(%-?%d+)\n(.*)$")
if not body then body = out end

reaper.ShowMessageBox(body ~= "" and body or "已完成", "RMF S3 同步", 0)
