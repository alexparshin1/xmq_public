# Задание: probes, дренаж и PDB для XMQ в Kubernetes

Репозиторий: `~/workspace/xmq_public`, ветка `1.2.1`.
Смежный репозиторий: `~/workspace/xmq_web_site` (только документация, см. задачу 3).

Цель: привести манифесты пилота (`doc/k8s-pilot/deploy.py`) и оператора
(`operator/controllers/xmqcluster_controller.go`) к состоянию, в котором под с брокером
переживает холодный старт, корректно выводится из Service при остановке и не может быть
вытеснен целиком при дренаже узла. Сам брокер (`server/`, `client/`) в этом задании **не
меняется**.

## Почему именно эти правки

1. **Нет `startupProbe`.** Liveness в манифестах объявлена как `periodSeconds: 10`; остальные
   поля берутся по умолчанию (`timeoutSeconds: 1`, `failureThreshold: 3`). Это 30 секунд от
   старта контейнера до kill. Брокер на старте читает конфигурацию, поднимает PostgreSQL и
   Redis, проверяет сертификаты и ждёт кластерный lease; на холодном узле это дольше 30 секунд,
   и kubelet начинает убивать здоровый процесс, после чего получается цикл рестартов.
2. **Нет дренажа перед остановкой.** `ServerController::readiness()` отвечает 200, пока живы
   объект сервера и lease, и не знает о SIGTERM. Значит, после удаления пода Service ещё
   несколько секунд шлёт новых клиентов в процесс, который уже останавливается: клиенты
   получают отказ в соединении и переподключаются на каждом rollout.
3. **Нет `PodDisruptionBudget`.** При дренаже узла (обновление кластера, `kubectl drain`)
   планировщик может снять все три пода кластера одновременно. Для кластера с одним lease это
   полная недоступность, а не деградация.
4. **Headless Service без `publishNotReadyAddresses`.** Кластерные линки ходят по DNS-именам
   `xmq-N.xmq.<ns>.svc.cluster.local`, а это имя попадает в endpoints только у готового пода.
   Пока узел не готов, соседи не могут его разрешить. Флаг включает публикацию адресов
   неготовых подов; на headless-сервисе это безопасно, потому что он не балансирует трафик
   клиентов.

## Общие правила

1. Не коммитить и не пушить. Не переформатировать соседний код, не переименовывать функции,
   не «улучшать» то, что не входит в задание.
2. Не трогать `server/`, `client/`, `utilities/`, `service/`, `xmq.wsdl`, `xmq.json`.
   Задание чисто манифестное. Если покажется, что без правки C++ не обойтись — остановиться и
   написать об этом в отчёте, а не делать.
3. Стиль комментариев в репозитории — объяснять **почему**, а не что. У каждого нового поля
   в манифесте должен быть короткий комментарий с причиной (холодный старт, дренаж, вытеснение,
   DNS), иначе правка будет отклонена на ревью.
4. Форматирование: Python — как в файле (2 пробела внутри словарей), Go — `gofmt`.
5. Документация на английском, как весь остальной текст в `doc/` и в коде.
6. Если что-то в задании не сходится с текущим кодом — остановиться и спросить, а не
   догадываться.

## Задача 1. Пилот: `doc/k8s-pilot/deploy.py`

### 1.1. Контейнер `xmq` в StatefulSet (сейчас строки ~225-240)

Заменить блок проб:

```yaml
        startupProbe:
          httpGet: {path: /healthz, port: 9184}
          periodSeconds: 2
          timeoutSeconds: 2
          failureThreshold: 60
        livenessProbe:
          httpGet: {path: /healthz, port: 9184}
          periodSeconds: 10
          timeoutSeconds: 2
          failureThreshold: 3
        readinessProbe:
          httpGet: {path: /readyz, port: 9184}
          periodSeconds: 5
          timeoutSeconds: 2
          failureThreshold: 2
```

`startupProbe` держит liveness выключенной до первого успеха: 60 попыток по 2 секунды это
две минуты на старт. `timeoutSeconds: 2` нужен потому, что экспортёр отвечает из того же
процесса, что и брокер: под нагрузкой одного секунды может не хватить, и проба оборвётся
раньше ответа.

### 1.2. Дренаж и grace period

В тот же контейнер добавить `lifecycle`:

```yaml
        lifecycle:
          preStop:
            exec: {command: ["sleep", "10"]}
```

и в `spec.template.spec` StatefulSet — `terminationGracePeriodSeconds: 45`.

Причина: удаление endpoints и SIGTERM идут параллельно, и `sleep` в preStop даёт kube-proxy
время убрать под из правила, пока процесс ещё принимает соединения. 45 секунд общего грейса
оставляют 35 секунд на штатное завершение.

### 1.3. PDB

Добавить отдельный манифест (рядом с остальными `apply("""...""")`):

```yaml
apiVersion: policy/v1
kind: PodDisruptionBudget
metadata: {name: xmq, namespace: xmq}
spec:
  minAvailable: 2
  selector: {matchLabels: {app: xmq}}
```

Пилот всегда создаёт три реплики, поэтому `minAvailable: 2` — константа, вычислять нечего.

### 1.4. Headless Service

В сервис `xmq` (строки ~155-166) добавить `publishNotReadyAddresses: true`. В NodePort-сервис
`xmq-nodeport` — **не добавлять**: он обслуживает клиентов и обязан отдавать только готовые
поды.

## Задача 2. Оператор: `operator/controllers/xmqcluster_controller.go`

### 2.1. Пробы контейнера (сейчас строки ~335-341)

Те же три пробы с теми же числами, что в 1.1, в `corev1.Probe`:

```go
StartupProbe: &corev1.Probe{ProbeHandler: corev1.ProbeHandler{
    HTTPGet: &corev1.HTTPGetAction{Path: "/healthz", Port: intstrFromInt(9184)}},
    PeriodSeconds: 2, TimeoutSeconds: 2, FailureThreshold: 60},
LivenessProbe: &corev1.Probe{ProbeHandler: corev1.ProbeHandler{
    HTTPGet: &corev1.HTTPGetAction{Path: "/healthz", Port: intstrFromInt(9184)}},
    PeriodSeconds: 10, TimeoutSeconds: 2, FailureThreshold: 3},
ReadinessProbe: &corev1.Probe{ProbeHandler: corev1.ProbeHandler{
    HTTPGet: &corev1.HTTPGetAction{Path: "/readyz", Port: intstrFromInt(9184)}},
    PeriodSeconds: 5, TimeoutSeconds: 2, FailureThreshold: 2},
```

### 2.2. Дренаж

`Lifecycle: &corev1.Lifecycle{PreStop: &corev1.LifecycleHandler{Exec: &corev1.ExecAction{Command: []string{"sleep", "10"}}}}`
в контейнер и `TerminationGracePeriodSeconds: ptr.To(int64(45))` в `PodSpec`.
`ptr` — `k8s.io/utils/ptr`, уже есть в зависимостях controller-runtime; если его нет в
`go.mod`, использовать локальную переменную `grace := int64(45)` и `&grace`, не добавлять
новых зависимостей.

### 2.3. PDB

Новая функция `ensurePodDisruptionBudget(ctx, cluster, replicas)` по образцу
`ensureServices` (строки ~243-271), вызывается из `Reconcile` сразу после `ensureServices`.

- `replicas > 1` → `MinAvailable: intstr.FromInt32(replicas - 1)`;
- `replicas == 1` → `MaxUnavailable: intstr.FromInt32(1)` (иначе PDB навсегда блокирует
  дренаж узла).

Функция должна быть идемпотентной: `controllerutil.CreateOrUpdate` и
`ctrl.SetControllerReference`, как у остальных объектов.

### 2.4. RBAC

В `operator/config/rbac/rbac.yaml` добавить в `ClusterRole` правило:

```yaml
  - apiGroups: [policy]
    resources: [poddisruptionbudgets]
    verbs: [get, list, watch, create, update, patch, delete]
```

### 2.5. Headless Service

В `ensureServices` у headless-сервиса (`ClusterIP: ClusterIPNone`, строки ~246-253) поставить
`PublishNotReadyAddresses: true`. У NodePort-сервиса не ставить.

## Задача 3. Документация

### 3.1. `doc/Prometheus.md`

В разделе «Health probes» заменить YAML-фрагмент на полный (startup + liveness + readiness с
числами из 1.1) и добавить абзац: liveness проверяет только живость процесса и не должна
зависеть от lease, иначе failover одного узла перезапускает остальные; `/readyz` — наоборот,
единственная проба, которая видит lease.

### 3.2. `doc/KubernetesPilot-1.2.1.md`

- В список того, что даёт кластер (строки ~10-15), добавить PodDisruptionBudget.
- В разделе 8 («Check probes, metrics and TLS») добавить проверки: `kubectl get pdb -n xmq`
  показывает `minAvailable: 2` и `ALLOWED DISRUPTIONS 1`; `kubectl get endpoints -n xmq xmq`
  перечисляет три адреса.
- Короткий абзац «Stopping a pod»: preStop 10 с, grace 45 с, readiness уходит в 503 до
  SIGTERM; при rollout pods заменяются по одному.
- В перечень создаваемых объектов (~строка 152) добавить PDB.

### 3.3. `doc/OperatorPilot-1.2.1.md`

То же по смыслу для оператора: PDB, дренаж, проверки.

### 3.4. `~/workspace/xmq_web_site`

Страница `src/documentation/PrometheusDocumentation.jsx`, раздел «Health probes» (строки
~94-110). Добавить тот же YAML-фрагмент (в JSX — внутри `{`...`}` шаблонной строки в
`<pre className="userManualCode">`) и одно предложение про startup-пробу и дренаж.
Остальные страницы сайта эти документы не дублируют — новых страниц не создавать.

### 3.5. `CHANGELOG.md`

В секцию `## 1.2.1 — unreleased`, подраздел `### Changed`, один пункт:

> **The Kubernetes pilot and the operator drain a broker before stopping it, start it without
> a liveness race, and cannot lose all three pods to a node drain.** The manifests gained a
> `startupProbe`, a `preStop` pause, a `terminationGracePeriodSeconds`, a
> `PodDisruptionBudget` and `publishNotReadyAddresses` on the headless service; the probe
> timeouts and thresholds are stated instead of inherited.

## Проверка, которую нужно выполнить и показать в отчёте

1. `python3 -m py_compile doc/k8s-pilot/deploy.py`
2. Собрать манифесты без кластера, подставив заглушку `kubectl`:

```bash
mkdir -p /tmp/opencode/kubectl-stub /tmp/opencode/manifests
printf '#!/bin/sh\ncat >> /tmp/opencode/manifests/all.yaml\necho "---" >> /tmp/opencode/manifests/all.yaml\n' \
  > /tmp/opencode/kubectl-stub/kubectl
chmod +x /tmp/opencode/kubectl-stub/kubectl
PATH=/tmp/opencode/kubectl-stub:$PATH python3 doc/k8s-pilot/deploy.py
grep -c "startupProbe" /tmp/opencode/manifests/all.yaml        # >= 1
grep -c "terminationGracePeriodSeconds: 45" /tmp/opencode/manifests/all.yaml  # 1
grep -c "preStop" /tmp/opencode/manifests/all.yaml             # >= 1
grep -c "publishNotReadyAddresses: true" /tmp/opencode/manifests/all.yaml     # 1
grep -c "kind: PodDisruptionBudget" /tmp/opencode/manifests/all.yaml          # 1
```

3. Оператор:

```bash
cd operator && gofmt -l . && go build ./... && go vet ./... && go test ./...
```

`gofmt -l` ничего не печатает. `go test` сейчас проходит без тестов — это ожидаемо, тесты в
этом задании не пишутся.

4. `git diff --stat` — в диффе только перечисленные файлы.

## Критерии приёмки

- [ ] В пилоте: startup/liveness/readiness с числами из 1.1, preStop, grace 45, PDB
      `minAvailable: 2`, `publishNotReadyAddresses` только на headless-сервисе.
- [ ] В операторе: то же, PDB через `CreateOrUpdate`, RBAC для `policy`, grace через
      существующие зависимости.
- [ ] `doc/Prometheus.md`, оба пилотных документа, страница сайта и `CHANGELOG.md` обновлены
      согласованно; текст описывает именно то, что сделано.
- [ ] Комментарии объясняют причину каждого нового поля.
- [ ] Ни одного изменения в `server/`, `client/`, `utilities/`, `service/`, схемах.
- [ ] Ничего не закоммичено.

## Что будет отклонено на ревью

- `startupProbe` с `failureThreshold: 3` и `periodSeconds: 10` (те же 30 секунд, только
  другим способом).
- `preStop` через `httpGet` на `/readyz` — проба не умеет возвращать 503 по команде, а
  добавлять для этого код в брокер в этом задании нельзя.
- PDB с `minAvailable: 3` при трёх репликах (блокирует любой дренаж) или `maxUnavailable`
  без учёта `replicas == 1`.
- `publishNotReadyAddresses` на NodePort-сервисе.
- Правка `readiness()` или добавление «draining»-флага в C++ «попутно».
- Документация, обещающая hot-reload конфигурации или изменение probe-семантики.
