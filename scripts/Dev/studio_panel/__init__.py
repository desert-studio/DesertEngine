"""studio_panel - the studio's one panel (STUDIO-PANEL, GOALS.md section 11): one server on 127.0.0.1, one API for the
page, the lead and the agents, one job queue on the machine's GPU.

  api.py       the contract every module builds against (routes, kinds, records, machine facts)
  server.py    the HTTP server, Server-Sent Events, the watcher thread
  jobs.py      the journal of jobs (event-sourced, fsynced) and the scheduler per resource class
  hooks.py     the PreToolUse Bash hook chain of .claude/settings.json, run before a job starts
  job_proc.py  one job as its own process: the server may die without losing it
  readers.py   what the page shows, read from the files the tools write (read only)

The modules import each other flat (`import api`): each puts this folder on sys.path, as readers.py and selftest.py
do. The client is scripts/Dev/panel.py; a test server on a temporary home is server.make_server(home, port).
"""
