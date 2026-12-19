{{- define "pixie-operator.name" -}}
{{- default .Chart.Name .Values.name | trunc 63 | trimSuffix "-" -}}
{{- end -}}

{{- define "pixie-operator.fullname" -}}
{{- if contains .Chart.Name .Release.Name -}}
{{- .Release.Name | trunc 63 | trimSuffix "-" -}}
{{- else -}}
{{- printf "%s-operator" .Release.Name | trunc 63 | trimSuffix "-" -}}
{{- end -}}
{{- end -}}

{{- define "pixie-operator.labels" -}}
app.kubernetes.io/name: {{ include "pixie-operator.name" . }}
app.kubernetes.io/instance: {{ .Release.Name }}
app.kubernetes.io/managed-by: {{ .Release.Service }}
app.kubernetes.io/version: {{ .Chart.AppVersion | quote }}
{{- end -}}

{{- define "pixie-operator.serviceAccountName" -}}
{{- if .Values.operator.serviceAccount.name -}}
{{- .Values.operator.serviceAccount.name -}}
{{- else -}}
{{- printf "%s-service-account" (include "pixie-operator.fullname" .) -}}
{{- end -}}
{{- end -}}

{{- define "pixie-operator.deleterServiceAccountName" -}}
{{- printf "%s-deleter-service-account" (include "pixie-operator.fullname" .) -}}
{{- end -}}
