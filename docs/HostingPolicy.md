# 호스팅 볼륨과 접근 정책

## 책임과 신뢰 경계

`HostPolicy`는 애플리케이션이 제공한 상태와 명령을 받아 새 상태와 결과를 반환하는 순수 정책 계산기이다. 자체 파일, 장치, 네트워크, 프로세스, 자격 증명 또는 전역 상태에 접근하지 않는다. 호출자는 상태의 저장·수명·동시 접근을 관리하고 변경 명령과 관측값을 신뢰할 수 있는 로컬 관리 경로에서만 제출한다. 호출자는 JSON과 별도로 신뢰 경계인 `Control`, `Observation`, `Request`를 지정하며, `Request`는 등록·권한 변경·관측값 입력을 거부한다. 원격 입력으로 신뢰 경계를 결정해서는 안 된다.

볼륨은 독립 ID, 표시 이름, 절대 루트 경로 및 `directory` 또는 `disk` 유형으로 등록한다. 물리 디스크 유형에는 호출자가 확인한 안정적인 장치 ID가 필요하다. 정책의 경로 검증은 문자열 형태만 검증한다. 호출자는 등록 전후에 실제 경로, 마운트, 장치 정체성과 교체 여부를 검증하고 안전하게 루트에 고정된 파일 구현을 관리해야 한다. 동일하거나 중첩된 루트는 다른 권한으로 우회하지 못하도록 거부한다. 심볼릭 링크와 파일 시스템 별칭·대소문자 규칙에 따른 모든 별칭은 호출자가 검증해야 한다.

사용자 ID, 기기 ID 및 에이전트 ID의 조합별로 `list`, `read`, `write`, `monitor` 권한을 부여한다. 에이전트 ID의 빈 문자열은 에이전트가 아닌 요청을 뜻하며 와일드카드가 아니다. ID와 `authenticated` 표시는 네트워크 페이로드가 아닌 신뢰된 인증 계층에서 공급해야 한다. 인증되지 않았거나 일치하는 명시적 허용이 없으면 거부한다. 파일 동작은 `list`→`list`, `stat`·`read`→`read`, `write`·`mkdir`→`write`로 제한한다. 볼륨 목록에는 허용된 볼륨의 ID·이름·유형만 포함하며 로컬 경로나 장치 ID는 포함하지 않는다.

등록 해제 시 해당 볼륨의 권한과 관측값을 함께 제거한다. 같은 ID를 다시 등록하더라도 이전 권한이 되살아나지 않는다. 관측 명령은 호출자가 제공한 연결 상태, 총 용량, 가용 용량과 건강 상태를 검증하여 보존한다. 허용된 사용자만 이를 조회할 수 있다. 이 정책 계산기는 S.M.A.R.T. 읽기나 디스크 감시 자체를 수행하지 않는다.

## 연결 및 한계

소비 애플리케이션은 신뢰된 신원을 구축하고 각 요청마다 `authorize` 결과를 확인한 후 등록 당시 고정한 `FileShare` 또는 자체 안전한 파일 제공자를 호출한다. 권한 변경과 요청 실행 사이의 순서도 애플리케이션이 동기화해야 한다. 기존 `Peer`/`LanPeer`의 ID 문자열만으로 사용자·기기·에이전트 인증이 완료된 것으로 간주해서는 안 된다. 기존 `FileShare`는 청크 읽기, 최대 256 KiB의 신규 파일 생성 및 디렉터리 생성을 제공하며 대형 업로드나 덮어쓰기를 제공하지 않는다.

독립 데몬 수명 관리, LAN 자동 탐색, S.M.A.R.T. 수집, 실제 동기화 및 CPU·GPU 작업 실행은 이 정책 계산기에 포함되지 않는다. 기존 중계/TLS와 `StorageBridge`는 별도 기능이며 이 정책과 자동으로 연결되지 않는다. 시스템 통합을 완료하기 전에는 이를 전체 호스팅 구현으로 취급하지 않는다.

## 루트 연결 및 용량 관측

`VolumeProbe`는 호출자가 제공한 절대 루트만 한 번 관측하고 연결 여부, 루트 핸들의 파일 시스템·파일 식별자, 총·가용 바이트를 반환한다. 첫 관측에서 얻은 식별자를 다음 관측에 제공하면 교체된 루트를 연결 상태로 처리하지 않는다. 이 식별자는 현재 마운트와 루트의 변경 감지용이며 영구적인 물리 디스크 일련번호가 아니다. 연결 실패와 용량 계산 실패는 명시적 오류이고, 건강 상태 및 S.M.A.R.T. 정보는 별도 수집기가 없으면 `unknown`이다. 호출자가 관측 시점과 상태 갱신을 관리한다.

## 명령과 Python 사용

- `register`: `volume`에 `id`, `name`, `root`, `kind`, `diskId`를 지정한다. `directory`의 `diskId`는 빈 문자열이고 `disk`는 비어 있지 않은 별도의 장치 ID를 요구한다.
- `unregister`: `volumeId`를 제거한다.
- `grant`: `volumeId`, 인증된 `identity`, `permissions`를 지정하며 같은 신원의 기존 권한을 교체한다. `revoke`는 같은 신원의 권한을 삭제한다.
- `list`, `authorize`, `status`: `identity`는 호출자가 검증해 만든 객체이며 각각 `volumes`, 허용 여부, 관측값을 반환한다. `authorize`에는 `volumeId`, `fileOperation`이 필요하다.
- `observe`: 로컬 관측자가 `volumeId`와 `status`를 지정한다. `status`는 `connected` 불리언, 부호 없는 십진 문자열 `totalBytes`·`availableBytes`, `health`를 포함한다. 건강 상태는 `healthy`, `warning`, `failed`, `unknown` 중 하나이다.

`HostPolicy` 결과의 `state`는 로컬 전용이며 원격 응답에 그대로 넣지 않는다. Python 모듈은 설치 위치의 `share/iiWebServer/python/ii_web_server`에 있다. 공유 라이브러리 경로를 명시해 `HostPolicy(library_path)` 또는 `VolumeProbe(library_path)`를 구성한다. `HostPolicy.execute(state, command, authority="control" | "observation" | "request")`는 `state`와 `response`를 반환한다. `VolumeProbe.execute(root, expected=None)`는 연결 여부와 용량 또는 오류를 반환하며, 다음 관측에는 이전 결과의 `identity`를 전달할 수 있다. Python의 용량 정수는 `observe` 명령에 넣기 전에 십진 문자열로 변환한다. C API는 `HostPolicyC.h`와 `VolumeProbeC.h`에서 노출한다.
