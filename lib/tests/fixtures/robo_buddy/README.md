# Robo-Buddy A2A fixtures

Pinned to [Agent2Agent v0.3.0](https://github.com/a2aproject/A2A/tree/v0.3.0), specifically the [JSON schema](https://raw.githubusercontent.com/a2aproject/A2A/v0.3.0/specification/json/a2a.json). In `a2a-v0.3.0.json`, `send` and `clarify` are `SendMessageRequest` examples; `input_required`, `completed`, `failed` and `canceled` are `SendMessageSuccessResponse` examples. The top-level collection is a fixture index, not a wire message. The review fields inside each `DataPart` are HaiCode-specific.

Initial messages omit `taskId` and `contextId`; a clarification reuses both from the `input-required` task. A completed task carries feedback in an artifact; failed and canceled tasks carry none. The in-process design uses these message shapes but does not implement the HTTP transport required for A2A interoperability.

To check the fixtures against the upstream schema on a machine with Python and the `jsonschema` package:

```sh
curl -fsSL https://raw.githubusercontent.com/a2aproject/A2A/v0.3.0/specification/json/a2a.json -o /tmp/a2a-v0.3.0-schema.json
python3 - <<'PY'
import json
from jsonschema import Draft7Validator

with open('/tmp/a2a-v0.3.0-schema.json') as f:
    definitions = json.load(f)['definitions']
with open('lib/tests/fixtures/robo_buddy/a2a-v0.3.0.json') as f:
    fixtures = json.load(f)
for name, fixture in fixtures.items():
    if name == 'protocol':
        continue
    shape = 'SendMessageRequest' if name in ('send', 'clarify') else 'SendMessageSuccessResponse'
    Draft7Validator({'definitions': definitions, '$ref': '#/definitions/' + shape}).validate(fixture)
PY
```
