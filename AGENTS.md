# Workspace Rules

## STRICT DIRECTORY BOUNDARY (ALWAYS ENFORCE)

- **STAY IN THIS DIRECTORY ONLY**: Operate strictly within `/Users/apple/Code/hp1008_driver` and its subdirectories.
- **DO NOT ACCESS THE PARENT DIRECTORY**: Never read, list, search, inspect, traverse, or modify any file or folder in the parent directory (`/Users/apple/Code`) or any sibling directories.
- **NO `..` TRAVERSAL**: Do not use relative parent paths (`..`) or absolute paths pointing outside `/Users/apple/Code/hp1008_driver` in any file tools or shell commands.
- **SUBAGENTS & SCRIPTS**: Any subagent, script, build command, or tool invoked in this workspace must obey this exact same restriction.
