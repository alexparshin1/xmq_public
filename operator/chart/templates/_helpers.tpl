{{/*
Labels shared by every object the chart creates. app.kubernetes.io/instance
is the release name, which is what makes `helm list` and `kubectl get` agree.
*/}}
{{- define "xmq-operator.labels" -}}
app.kubernetes.io/name: {{ .Chart.Name }}
app.kubernetes.io/instance: {{ .Release.Name }}
app.kubernetes.io/managed-by: {{ .Release.Service }}
app.kubernetes.io/version: {{ .Chart.AppVersion | quote }}
helm.sh/chart: {{ printf "%s-%s" .Chart.Name .Chart.Version | replace "+" "_" }}
{{- end }}

{{/*
Pod labels. Kept separate because the Deployment selector must stay stable:
changing a pod label here must not change the selector.
*/}}
{{- define "xmq-operator.podLabels" -}}
app.kubernetes.io/name: {{ .Chart.Name }}
app.kubernetes.io/instance: {{ .Release.Name }}
{{- end }}